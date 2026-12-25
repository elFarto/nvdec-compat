#include "surface.h"

#include <errno.h>
#include <stdbool.h>
#include <stdlib.h>
#include <time.h>

#include <drm_fourcc.h>
#include <va/va_drmcommon.h>

#include "context.h"
#include "driver.h"
#include "drm/fourcc.h"
#include "drm/layout.h"
#include "fourcc.h"

typedef struct nv_va_fourcc_map {
   uint32_t va_fourcc;
   uint32_t drm_fourcc;
} nv_va_fourcc_map;

static const nv_va_fourcc_map va_fourcc_map[] = {
    {VA_FOURCC_NV12, DRM_FORMAT_NV12},
    {VA_FOURCC_NV21, DRM_FORMAT_NV21},
    {VA_FOURCC_P208, DRM_FORMAT_NV16},
    {VA_FOURCC('N', 'V', '1', '6'), DRM_FORMAT_NV16},
    {VA_FOURCC('N', 'V', '6', '1'), DRM_FORMAT_NV61},
    {VA_FOURCC_P010, DRM_FORMAT_P010},
    {VA_FOURCC_P012, DRM_FORMAT_P012},
    {VA_FOURCC_P016, DRM_FORMAT_P016},
    {VA_FOURCC_P210, DRM_FORMAT_P210},
    {VA_FOURCC_P212, DRM_FORMAT_P212},
    {VA_FOURCC_I420, DRM_FORMAT_YUV420},
    {VA_FOURCC_444P, DRM_FORMAT_YUV444},
};

uint32_t nv_va_fourcc_from_drm(uint32_t drm_fourcc) {
   for (size_t i = 0; i < sizeof va_fourcc_map / sizeof *va_fourcc_map; ++i) {
      if (va_fourcc_map[i].drm_fourcc == drm_fourcc) {
         return va_fourcc_map[i].va_fourcc;
      }
   }
   return 0;
}

static bool rt_format_matches(uint32_t format, const nv_format* candidate) {
   if (!candidate || candidate->plane_count < 2) {
      return false;
   }
   bool is_420 = candidate->planes[1].x_divisor == 2 && candidate->planes[1].y_divisor == 2;
   bool is_422 = candidate->planes[1].x_divisor == 2 && candidate->planes[1].y_divisor == 1;
   bool is_444 = candidate->plane_count >= 3 && candidate->planes[1].x_divisor == 1 && candidate->planes[1].y_divisor == 1;
   switch (format) {
      case VA_RT_FORMAT_YUV420:
         return candidate->bit_depth == 8 && is_420;
      case VA_RT_FORMAT_YUV422:
         return candidate->bit_depth == 8 && is_422;
      case VA_RT_FORMAT_YUV444:
         return candidate->bit_depth == 8 && is_444;
      case VA_RT_FORMAT_YUV420_10:
         return candidate->bit_depth == 10 && is_420;
      case VA_RT_FORMAT_YUV422_10:
         return candidate->bit_depth == 10 && is_422;
      case VA_RT_FORMAT_YUV444_10:
         return candidate->bit_depth == 10 && is_444;
      case VA_RT_FORMAT_YUV420_12:
         return candidate->bit_depth == 12 && is_420;
      case VA_RT_FORMAT_YUV422_12:
         return candidate->bit_depth == 12 && is_422;
      case VA_RT_FORMAT_YUV444_12:
         return candidate->bit_depth == 12 && is_444;
      default:
         return false;
   }
}

static bool map_va_fourcc(uint32_t va_fourcc, uint32_t* drm_fourcc) {
   for (size_t i = 0; i < sizeof va_fourcc_map / sizeof *va_fourcc_map; ++i) {
      if (va_fourcc_map[i].va_fourcc == va_fourcc) {
         *drm_fourcc = va_fourcc_map[i].drm_fourcc;
         return true;
      }
   }
   return false;
}

static bool read_int_attr(const VASurfaceAttrib* attr, uint32_t* value) {
   if (attr->value.type != VAGenericValueTypeInteger || attr->value.value.i < 0) {
      return false;
   }
   *value = (uint32_t)attr->value.value.i;
   return true;
}

VAStatus nv_va_surface_desc_parse(const rm_profile* profile, uint32_t format, uint32_t width, uint32_t height, const VASurfaceAttrib* attribs,
                                  uint32_t num_attribs, uint32_t index, nv_surface_desc* out) {
   if (!profile || !out || !width || !height || (num_attribs > 0 && !attribs)) {
      return VA_STATUS_ERROR_INVALID_PARAMETER;
   }

   size_t format_count = 0;
   const nv_format* formats = nv_format_table(&format_count);
   uint32_t fourcc = 0;
   for (size_t i = 0; i < format_count; ++i) {
      if (rt_format_matches(format, &formats[i]) && rm_profile_supports_fourcc(profile, formats[i].fourcc)) {
         fourcc = formats[i].fourcc;
         break;
      }
   }
   if (!fourcc) {
      return VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT;
   }

   bool have_pixel_format = false;
   uint32_t pixel_format = 0;
   const uint64_t* modifiers = NULL;
   uint32_t modifier_count = 0;
   uint32_t usage = NV_SURFACE_USAGE_DECODE | NV_SURFACE_USAGE_REFERENCE;

   for (uint32_t i = 0; i < num_attribs; ++i) {
      const VASurfaceAttrib* attr = &attribs[i];
      switch (attr->type) {
         case VASurfaceAttribPixelFormat:
            if (!read_int_attr(attr, &pixel_format)) {
               return VA_STATUS_ERROR_INVALID_PARAMETER;
            }
            have_pixel_format = true;
            break;
         case VASurfaceAttribDRMFormatModifiers: {
            if (attr->value.type != VAGenericValueTypePointer) {
               return VA_STATUS_ERROR_INVALID_PARAMETER;
            }
            const VADRMFormatModifierList* list = attr->value.value.p;
            if (!list) {
               return VA_STATUS_ERROR_INVALID_PARAMETER;
            }
            /* va_drmcommon.h specifies one modifier list per surface. */
            list += index;
            if (list->num_modifiers > 0) {
               if (!list->modifiers) {
                  return VA_STATUS_ERROR_INVALID_PARAMETER;
               }
               modifiers = list->modifiers;
               modifier_count = list->num_modifiers;
            }
            break;
         }
         case VASurfaceAttribUsageHint: {
            uint32_t hint = 0;
            if (!read_int_attr(attr, &hint)) {
               return VA_STATUS_ERROR_INVALID_PARAMETER;
            }
            if (hint & (VA_SURFACE_ATTRIB_USAGE_HINT_DISPLAY | VA_SURFACE_ATTRIB_USAGE_HINT_EXPORT)) {
               usage |= NV_SURFACE_USAGE_EXPORT;
            }
            break;
         }
         case VASurfaceAttribMemoryType: {
            uint32_t memory_type = 0;
            if (!read_int_attr(attr, &memory_type)) {
               return VA_STATUS_ERROR_INVALID_PARAMETER;
            }
            if (memory_type & ~VA_SURFACE_ATTRIB_MEM_TYPE_VA) {
               return VA_STATUS_ERROR_UNSUPPORTED_MEMORY_TYPE;
            }
            break;
         }
         case VASurfaceAttribExternalBufferDescriptor:
            return VA_STATUS_ERROR_UNSUPPORTED_MEMORY_TYPE;
         default:
            break;
      }
   }

   if (have_pixel_format) {
      uint32_t drm_fourcc = 0;
      if (!map_va_fourcc(pixel_format, &drm_fourcc) || !rt_format_matches(format, nv_format_find(drm_fourcc)) ||
          !rm_profile_supports_fourcc(profile, drm_fourcc)) {
         return VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT;
      }
      fourcc = drm_fourcc;
   }

   *out = (nv_surface_desc){
       .width = width,
       .height = height,
       .fourcc = fourcc,
       .usage = usage,
       .modifiers = modifiers,
       .modifier_count = modifier_count,
   };
   return VA_STATUS_SUCCESS;
}

static VAStatus status_from_rc(int rc) {
   switch (rc) {
      case 0:
         return VA_STATUS_SUCCESS;
      case -EINVAL:
         return VA_STATUS_ERROR_INVALID_PARAMETER;
      case -ENOMEM:
      case -ENOSPC:
         return VA_STATUS_ERROR_ALLOCATION_FAILED;
      case -ENOTSUP:
         return VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT;
      case -ERANGE:
      case -EOVERFLOW:
         return VA_STATUS_ERROR_RESOLUTION_NOT_SUPPORTED;
      default:
         return VA_STATUS_ERROR_UNKNOWN;
   }
}

int nv_va_surface_pool_init(nv_va_surface_pool* pool) {
   if (!pool) {
      return -EINVAL;
   }
   *pool = (nv_va_surface_pool){0};
   int rc = pthread_mutex_init(&pool->lock, NULL);
   if (rc) {
      return -rc;
   }
   return 0;
}

static void destroy_surface(void* object) {
   surface_unref(object);
}

void nv_va_surface_pool_fini(nv_va_surface_pool* pool) {
   if (!pool) {
      return;
   }
   pthread_mutex_lock(&pool->lock);
   nv_va_pool objects = pool->objects;
   pool->objects = (nv_va_pool){0};
   pthread_mutex_unlock(&pool->lock);

   nv_va_pool_fini(&objects, destroy_surface);
   pthread_mutex_destroy(&pool->lock);
}

static bool frontend_supports_fourcc(const nv_va_codec_ops* ops, const nv_decode_codec_caps* caps, uint32_t drm_fourcc) {
   uint32_t va_fourcc = nv_va_fourcc_from_drm(drm_fourcc);
   if (!va_fourcc || !ops || !ops->surface_attributes) {
      return false;
   }
   VASurfaceAttrib attrs[8];
   unsigned count = sizeof attrs / sizeof *attrs;
   if (ops->surface_attributes(caps, attrs, &count) != VA_STATUS_SUCCESS) {
      return false;
   }
   if (count > sizeof attrs / sizeof *attrs) {
      count = sizeof attrs / sizeof *attrs;
   }
   for (unsigned i = 0; i < count; ++i) {
      if (attrs[i].type == VASurfaceAttribPixelFormat && attrs[i].value.type == VAGenericValueTypeInteger && (uint32_t)attrs[i].value.value.i == va_fourcc) {
         return true;
      }
   }
   return false;
}

VAStatus nv_va_profiles_check_surface(const nv_va_profiles* profiles, uint32_t drm_fourcc, uint32_t width, uint32_t height) {
   if (!profiles) {
      return VA_STATUS_ERROR_INVALID_PARAMETER;
   }
   bool have_format = false;
   for (unsigned i = 0; i < NV_DECODE_CODEC_COUNT; ++i) {
      const nv_decode_codec_caps* caps = &profiles->hardware.codecs[i];
      const nv_va_codec_ops* frontend = profiles->frontend[i];
      if (!caps->supported || !frontend || !profiles->backend[i] || !frontend_supports_fourcc(frontend, caps, drm_fourcc)) {
         continue;
      }
      have_format = true;
      if (width <= caps->max_surface_width && height <= caps->max_surface_height) {
         return VA_STATUS_SUCCESS;
      }
   }
   return have_format ? VA_STATUS_ERROR_RESOLUTION_NOT_SUPPORTED : VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT;
}

static void destroy_created(nv_surface** created, uint32_t count) {
   for (uint32_t i = 0; i < count; ++i) {
      surface_unref(created[i]);
   }
   free(created);
}

VAStatus nv_va_surface_pool_create(nv_va_surface_pool* pool, nv_driver* drv, uint32_t format, uint32_t width, uint32_t height, const VASurfaceAttrib* attribs,
                                   uint32_t num_attribs, uint32_t count, VASurfaceID* ids) {
   if (!pool || !drv || !drv->rm || !ids || !count) {
      return VA_STATUS_ERROR_INVALID_PARAMETER;
   }
   rm_device* dev = drv->rm;

   nv_surface** created = calloc(count, sizeof *created);
   if (!created) {
      return VA_STATUS_ERROR_ALLOCATION_FAILED;
   }
   for (uint32_t i = 0; i < count; ++i) {
      nv_surface_desc desc;
      VAStatus status = nv_va_surface_desc_parse(&dev->profile, format, width, height, attribs, num_attribs, i, &desc);
      if (status != VA_STATUS_SUCCESS) {
         destroy_created(created, i);
         return status;
      }
      status = nv_va_profiles_check_surface(&drv->profiles, desc.fourcc, desc.width, desc.height);
      if (status != VA_STATUS_SUCCESS) {
         destroy_created(created, i);
         return status;
      }
      nv_presentation_surface_usage(&drv->presentation, &desc);
      int rc = surface_create(dev, &desc, &created[i]);
      if (rc) {
         destroy_created(created, i);
         return status_from_rc(rc);
      }
   }

   pthread_mutex_lock(&pool->lock);
   uint32_t inserted = 0;
   VAStatus status = VA_STATUS_SUCCESS;
   for (; inserted < count; ++inserted) {
      status = nv_va_pool_insert(drv, &pool->objects, created[inserted], &ids[inserted]);
      if (status != VA_STATUS_SUCCESS) {
         break;
      }
   }
   if (status != VA_STATUS_SUCCESS) {
      for (uint32_t i = 0; i < inserted; ++i) {
         nv_va_pool_remove(&pool->objects, ids[i]);
      }
   }
   pthread_mutex_unlock(&pool->lock);
   if (status != VA_STATUS_SUCCESS) {
      destroy_created(created, count);
      return status;
   }

   free(created);
   return VA_STATUS_SUCCESS;
}

nv_surface* nv_va_surface_pool_get(nv_va_surface_pool* pool, VASurfaceID id) {
   if (!pool || !id) {
      return NULL;
   }
   pthread_mutex_lock(&pool->lock);
   nv_surface* surface = nv_va_pool_get(&pool->objects, id);
   if (surface) {
      surface_ref(surface);
   }
   pthread_mutex_unlock(&pool->lock);
   return surface;
}

VAStatus nv_va_surface_pool_destroy(nv_va_surface_pool* pool, const VASurfaceID* ids, uint32_t count) {
   if (!pool || (count > 0 && !ids)) {
      return VA_STATUS_ERROR_INVALID_PARAMETER;
   }
   if (!count) {
      return VA_STATUS_SUCCESS;
   }

   nv_surface** surfaces = calloc(count, sizeof *surfaces);
   if (!surfaces) {
      return VA_STATUS_ERROR_ALLOCATION_FAILED;
   }

   pthread_mutex_lock(&pool->lock);
   for (uint32_t i = 0; i < count; ++i) {
      if (!nv_va_pool_get(&pool->objects, ids[i])) {
         pthread_mutex_unlock(&pool->lock);
         free(surfaces);
         return VA_STATUS_ERROR_INVALID_SURFACE;
      }
      for (uint32_t j = 0; j < i; ++j) {
         if (ids[j] == ids[i]) {
            pthread_mutex_unlock(&pool->lock);
            free(surfaces);
            return VA_STATUS_ERROR_INVALID_SURFACE;
         }
      }
   }

   for (uint32_t i = 0; i < count; ++i) {
      surfaces[i] = nv_va_pool_remove(&pool->objects, ids[i]);
   }
   pthread_mutex_unlock(&pool->lock);

   for (uint32_t i = 0; i < count; ++i) {
      surface_unref(surfaces[i]);
   }
   free(surfaces);
   return VA_STATUS_SUCCESS;
}

static uint32_t wait_timeout_ms(uint64_t timeout_ns) {
   if (timeout_ns == VA_TIMEOUT_INFINITE) {
      return UINT32_MAX;
   }
   uint64_t ms = (timeout_ns + 999999u) / 1000000u;
   return ms > UINT32_MAX ? UINT32_MAX : (uint32_t)ms;
}

/* Synchronous submission also holds the surface lock until the GPU release.
 * The recorded completion fence keeps the operation usable when submission
 * becomes asynchronous and does not require a monitor thread. */
VAStatus nv_va_surface_wait(nv_va_surface_pool* pool, VASurfaceID id, uint64_t timeout_ns, VASurfaceStatus* status) {
   nv_surface* surface = nv_va_surface_pool_get(pool, id);
   if (!surface) {
      return VA_STATUS_ERROR_INVALID_SURFACE;
   }
   int rc;
   if (timeout_ns == VA_TIMEOUT_INFINITE) {
      rc = pthread_mutex_lock(&surface->lock);
   } else if (!timeout_ns) {
      rc = pthread_mutex_trylock(&surface->lock);
   } else {
      struct timespec deadline;
      clock_gettime(CLOCK_MONOTONIC, &deadline);
      deadline.tv_sec += timeout_ns / 1000000000;
      deadline.tv_nsec += timeout_ns % 1000000000;
      if (deadline.tv_nsec >= 1000000000) {
         deadline.tv_nsec -= 1000000000;
         ++deadline.tv_sec;
      }
      rc = pthread_mutex_clocklock(&surface->lock, CLOCK_MONOTONIC, &deadline);
   }
   if (rc) {
      VAStatus result;
      if (rc == EBUSY || rc == ETIMEDOUT) {
         if (status) {
            *status = VASurfaceRendering;
            result = VA_STATUS_SUCCESS;
         } else {
            result = VA_STATUS_ERROR_TIMEDOUT;
         }
      } else {
         result = VA_STATUS_ERROR_OPERATION_FAILED;
      }
      surface_unref(surface);
      return result;
   }

   nv_fence fence = {0};
   bool have_fence = nv_fence_valid(&surface->last_write);
   bool failed = surface->decode_failed;
   if (have_fence && nv_fence_copy(&fence, &surface->last_write)) {
      have_fence = false;
      nv_fence_clear(&fence);
   }
   if (status) {
      bool complete = true;
      if (have_fence) {
         if (nv_fence_complete(&fence, &complete)) {
            complete = false;
         }
      }
      *status = complete ? VASurfaceReady : VASurfaceRendering;
      pthread_mutex_unlock(&surface->lock);
      nv_fence_clear(&fence);
      surface_unref(surface);
      return VA_STATUS_SUCCESS;
   }
   pthread_mutex_unlock(&surface->lock);

   int wait_rc = 0;
   if (have_fence) {
      wait_rc = nv_fence_wait(&fence, wait_timeout_ms(timeout_ns));
   }
   nv_fence_clear(&fence);
   surface_unref(surface);

   if (wait_rc) {
      return wait_rc == -ETIMEDOUT ? VA_STATUS_ERROR_TIMEDOUT : VA_STATUS_ERROR_OPERATION_FAILED;
   }
   return failed ? VA_STATUS_ERROR_DECODING_ERROR : VA_STATUS_SUCCESS;
}
