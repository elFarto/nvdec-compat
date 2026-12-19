#include "surface.h"

#include <errno.h>
#include <stdbool.h>
#include <stdlib.h>
#include <time.h>

#include <drm_fourcc.h>
#include <classes/dma-copy/clc1b5.h>
#include <va/va_drmcommon.h>

#include "driver.h"
#include "drm/layout.h"

#define NV_VA_SURFACE_INDEX_BITS 16u
#define NV_VA_SURFACE_MAX_SLOTS (1u << NV_VA_SURFACE_INDEX_BITS)
#define NV_VA_SURFACE_INDEX_MASK (NV_VA_SURFACE_MAX_SLOTS - 1u)

typedef struct nv_va_fourcc_map {
    uint32_t va_fourcc;
    uint32_t drm_fourcc;
} nv_va_fourcc_map;

static const nv_va_fourcc_map va_fourcc_map[] = {
    { VA_FOURCC_NV12, DRM_FORMAT_NV12 },
    { VA_FOURCC_NV21, DRM_FORMAT_NV21 },
    { VA_FOURCC('N', 'V', '1', '6'), DRM_FORMAT_NV16 },
    { VA_FOURCC('N', 'V', '6', '1'), DRM_FORMAT_NV61 },
    { VA_FOURCC_P010, DRM_FORMAT_P010 },
    { VA_FOURCC_P012, DRM_FORMAT_P012 },
    { VA_FOURCC_P016, DRM_FORMAT_P016 },
    { VA_FOURCC('P', '2', '1', '0'), DRM_FORMAT_P210 },
    { VA_FOURCC_I420, DRM_FORMAT_YUV420 },
    { VA_FOURCC_444P, DRM_FORMAT_YUV444 },
};

uint32_t nv_va_fourcc_from_drm(uint32_t drm_fourcc)
{
    for (size_t i = 0; i < sizeof va_fourcc_map / sizeof *va_fourcc_map; ++i) {
        if (va_fourcc_map[i].drm_fourcc == drm_fourcc) {
            return va_fourcc_map[i].va_fourcc;
        }
    }
    return 0;
}

static const uint32_t rt_yuv420_formats[] = {
    DRM_FORMAT_NV12,
    DRM_FORMAT_NV21,
    DRM_FORMAT_YUV420,
};

static const uint32_t rt_yuv422_formats[] = {
    DRM_FORMAT_NV16,
    DRM_FORMAT_NV61,
};

static const uint32_t rt_yuv420_10_formats[] = {
    DRM_FORMAT_P010,
};

static const uint32_t rt_yuv422_10_formats[] = {
    DRM_FORMAT_P210,
};

static const uint32_t rt_yuv420_12_formats[] = {
    DRM_FORMAT_P012,
};

static const uint32_t rt_yuv444_formats[] = {
    DRM_FORMAT_YUV444,
};

static bool rt_format_candidates(uint32_t format, const uint32_t **formats,
                                 size_t *count)
{
    switch (format) {
    case VA_RT_FORMAT_YUV420:
        *formats = rt_yuv420_formats;
        *count = sizeof rt_yuv420_formats / sizeof *rt_yuv420_formats;
        return true;
    case VA_RT_FORMAT_YUV422:
        *formats = rt_yuv422_formats;
        *count = sizeof rt_yuv422_formats / sizeof *rt_yuv422_formats;
        return true;
    case VA_RT_FORMAT_YUV420_10:
        *formats = rt_yuv420_10_formats;
        *count = sizeof rt_yuv420_10_formats / sizeof *rt_yuv420_10_formats;
        return true;
    case VA_RT_FORMAT_YUV422_10:
        *formats = rt_yuv422_10_formats;
        *count = sizeof rt_yuv422_10_formats / sizeof *rt_yuv422_10_formats;
        return true;
    case VA_RT_FORMAT_YUV420_12:
        *formats = rt_yuv420_12_formats;
        *count = sizeof rt_yuv420_12_formats / sizeof *rt_yuv420_12_formats;
        return true;
    case VA_RT_FORMAT_YUV444:
        *formats = rt_yuv444_formats;
        *count = sizeof rt_yuv444_formats / sizeof *rt_yuv444_formats;
        return true;
    default:
        return false;
    }
}

static bool candidates_contain(const uint32_t *formats, size_t count,
                               uint32_t fourcc)
{
    for (size_t i = 0; i < count; ++i) {
        if (formats[i] == fourcc) {
            return true;
        }
    }
    return false;
}

static bool layout_supports_fourcc(const nv_layout_caps *layout,
                                   uint32_t fourcc)
{
    for (uint32_t i = 0; i < layout->fourcc_count && i < 16; ++i) {
        if (layout->supported_fourccs[i] == fourcc) {
            return true;
        }
    }
    return false;
}

static bool map_va_fourcc(uint32_t va_fourcc, uint32_t *drm_fourcc)
{
    for (size_t i = 0; i < sizeof va_fourcc_map / sizeof *va_fourcc_map; ++i) {
        if (va_fourcc_map[i].va_fourcc == va_fourcc) {
            *drm_fourcc = va_fourcc_map[i].drm_fourcc;
            return true;
        }
    }
    return false;
}

static bool read_int_attr(const VASurfaceAttrib *attr, uint32_t *value)
{
    if (attr->value.type != VAGenericValueTypeInteger ||
        attr->value.value.i < 0) {
        return false;
    }
    *value = (uint32_t)attr->value.value.i;
    return true;
}

VAStatus nv_va_surface_desc_parse(const rm_device *dev, uint32_t format,
                                  uint32_t width, uint32_t height,
                                  const VASurfaceAttrib *attribs,
                                  uint32_t num_attribs,
                                  nv_surface_desc *out)
{
    if (!dev || !out || !width || !height ||
        (num_attribs > 0 && !attribs)) {
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }

    const uint32_t *candidates = NULL;
    size_t candidate_count = 0;
    if (!rt_format_candidates(format, &candidates, &candidate_count)) {
        return VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT;
    }

    uint32_t fourcc = 0;
    for (size_t i = 0; i < candidate_count; ++i) {
        if (layout_supports_fourcc(&dev->profile.layout, candidates[i])) {
            fourcc = candidates[i];
            break;
        }
    }
    if (!fourcc) {
        return VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT;
    }

    bool have_pixel_format = false;
    uint32_t pixel_format = 0;
    uint64_t modifier = 0;
    bool modifier_requested = false;
    uint32_t usage = NV_SURFACE_USAGE_DECODE | NV_SURFACE_USAGE_REFERENCE;

    for (uint32_t i = 0; i < num_attribs; ++i) {
        const VASurfaceAttrib *attr = &attribs[i];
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
            const VADRMFormatModifierList *list = attr->value.value.p;
            if (!list) {
                return VA_STATUS_ERROR_INVALID_PARAMETER;
            }
            if (list->num_modifiers > 0) {
                if (!list->modifiers) {
                    return VA_STATUS_ERROR_INVALID_PARAMETER;
                }
                modifier = list->modifiers[0];
                modifier_requested = true;
            }
            break;
        }
        case VASurfaceAttribUsageHint: {
            uint32_t hint = 0;
            if (!read_int_attr(attr, &hint)) {
                return VA_STATUS_ERROR_INVALID_PARAMETER;
            }
            if (hint & (VA_SURFACE_ATTRIB_USAGE_HINT_DISPLAY |
                        VA_SURFACE_ATTRIB_USAGE_HINT_EXPORT)) {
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
        if (!map_va_fourcc(pixel_format, &drm_fourcc) ||
            !candidates_contain(candidates, candidate_count, drm_fourcc) ||
            !layout_supports_fourcc(&dev->profile.layout, drm_fourcc)) {
            return VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT;
        }
        fourcc = drm_fourcc;
    }

    *out = (nv_surface_desc){
        .width = width,
        .height = height,
        .fourcc = fourcc,
        .usage = usage,
        .modifier = modifier,
        .modifier_requested = modifier_requested,
    };
    return VA_STATUS_SUCCESS;
}

static VAStatus status_from_rc(int rc)
{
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

int nv_va_surface_pool_init(nv_va_surface_pool *pool)
{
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

void nv_va_surface_pool_fini(nv_va_surface_pool *pool)
{
    if (!pool) {
        return;
    }
    pthread_mutex_lock(&pool->lock);
    nv_va_surface_slot *slots = pool->slots;
    uint32_t capacity = pool->capacity;
    pool->slots = NULL;
    pool->capacity = 0;
    pool->live = 0;
    pthread_mutex_unlock(&pool->lock);

    for (uint32_t i = 0; i < capacity; ++i) {
        if (slots[i].surface) {
            surface_destroy(slots[i].surface);
        }
    }
    free(slots);
    pthread_mutex_destroy(&pool->lock);
}

static void destroy_created(nv_surface **created, uint32_t count)
{
    for (uint32_t i = 0; i < count; ++i) {
        surface_destroy(created[i]);
    }
    free(created);
}

static bool pool_grow_locked(nv_va_surface_pool *pool, uint32_t required)
{
    if (pool->capacity >= required) {
        return true;
    }
    uint32_t new_capacity = pool->capacity ? pool->capacity : 16;
    while (new_capacity < required) {
        uint32_t doubled = new_capacity * 2;
        if (doubled <= new_capacity ||
            doubled > NV_VA_SURFACE_MAX_SLOTS) {
            new_capacity = required;
            break;
        }
        new_capacity = doubled;
    }
    if (new_capacity > NV_VA_SURFACE_MAX_SLOTS) {
        new_capacity = NV_VA_SURFACE_MAX_SLOTS;
    }

    nv_va_surface_slot *new_slots = realloc(
        pool->slots, (size_t)new_capacity * sizeof *new_slots);
    if (!new_slots) {
        return false;
    }
    for (uint32_t i = pool->capacity; i < new_capacity; ++i) {
        new_slots[i] = (nv_va_surface_slot){0};
    }
    pool->slots = new_slots;
    pool->capacity = new_capacity;
    return true;
}

VAStatus nv_va_surface_pool_create(nv_va_surface_pool *pool, rm_device *dev,
                                   uint32_t format, uint32_t width,
                                   uint32_t height,
                                   const VASurfaceAttrib *attribs,
                                   uint32_t num_attribs, uint32_t count,
                                   VASurfaceID *ids)
{
    if (!pool || !dev || !ids || !count ||
        count > NV_VA_SURFACE_MAX_SLOTS) {
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }

    nv_surface_desc desc = {0};
    VAStatus status = nv_va_surface_desc_parse(dev, format, width, height,
                                               attribs, num_attribs, &desc);
    if (status != VA_STATUS_SUCCESS) {
        return status;
    }

    nv_surface **created = calloc(count, sizeof *created);
    if (!created) {
        return VA_STATUS_ERROR_ALLOCATION_FAILED;
    }
    for (uint32_t i = 0; i < count; ++i) {
        int rc = surface_create(dev, &desc, &created[i]);
        if (rc) {
            destroy_created(created, i);
            return status_from_rc(rc);
        }
    }

    pthread_mutex_lock(&pool->lock);
    if (pool->live > NV_VA_SURFACE_MAX_SLOTS - count) {
        pthread_mutex_unlock(&pool->lock);
        destroy_created(created, count);
        return VA_STATUS_ERROR_ALLOCATION_FAILED;
    }
    uint32_t required = pool->live + count;
    if (!pool_grow_locked(pool, required)) {
        pthread_mutex_unlock(&pool->lock);
        destroy_created(created, count);
        return VA_STATUS_ERROR_ALLOCATION_FAILED;
    }

    uint32_t assigned = 0;
    for (uint32_t i = 0; i < pool->capacity && assigned < count; ++i) {
        nv_va_surface_slot *slot = &pool->slots[i];
        if (slot->surface) {
            continue;
        }
        uint32_t generation = slot->generation + 1;
        if (generation == 0 || generation >= 0xffffu) {
            generation = 1;
        }
        slot->generation = generation;
        slot->surface = created[assigned];
        ids[assigned] = (generation << NV_VA_SURFACE_INDEX_BITS) | i;
        ++assigned;
    }
    pool->live += assigned;
    pthread_mutex_unlock(&pool->lock);

    free(created);
    return VA_STATUS_SUCCESS;
}

nv_surface *nv_va_surface_pool_get(nv_va_surface_pool *pool,
                                   VASurfaceID id)
{
    if (!pool || !id) {
        return NULL;
    }
    uint32_t index = id & NV_VA_SURFACE_INDEX_MASK;
    uint32_t generation = id >> NV_VA_SURFACE_INDEX_BITS;
    pthread_mutex_lock(&pool->lock);
    nv_surface *surface = NULL;
    if (index < pool->capacity) {
        nv_va_surface_slot *slot = &pool->slots[index];
        if (slot->surface && slot->generation == generation) {
            surface = slot->surface;
            surface_ref(surface);
        }
    }
    pthread_mutex_unlock(&pool->lock);
    return surface;
}

VAStatus nv_va_surface_pool_destroy(nv_va_surface_pool *pool,
                                    const VASurfaceID *ids, uint32_t count)
{
    if (!pool || (count > 0 && !ids)) {
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }
    if (!count) {
        return VA_STATUS_SUCCESS;
    }

    nv_surface **surfaces = calloc(count, sizeof *surfaces);
    if (!surfaces) {
        return VA_STATUS_ERROR_ALLOCATION_FAILED;
    }

    pthread_mutex_lock(&pool->lock);
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t index = ids[i] & NV_VA_SURFACE_INDEX_MASK;
        uint32_t generation = ids[i] >> NV_VA_SURFACE_INDEX_BITS;
        if (!generation || index >= pool->capacity ||
            !pool->slots[index].surface ||
            pool->slots[index].generation != generation) {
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
        uint32_t index = ids[i] & NV_VA_SURFACE_INDEX_MASK;
        surfaces[i] = pool->slots[index].surface;
        pool->slots[index].surface = NULL;
        --pool->live;
    }
    pthread_mutex_unlock(&pool->lock);

    for (uint32_t i = 0; i < count; ++i) {
        surface_destroy(surfaces[i]);
    }
    free(surfaces);
    return VA_STATUS_SUCCESS;
}

bool nv_va_linear_nv12(const nv_driver *drv, const nv_surface *surface)
{
    const rm_profile *profile = &drv->rm->profile;
    return surface->fourcc == DRM_FORMAT_NV12 &&
           (profile->kind == RM_PROFILE_KEPLER ||
            (drv->presentation != NV_PRESENTATION_SAME_GPU &&
             profile->copy_class == PASCAL_DMA_COPY_B));
}

bool nv_va_native_nv12(const nv_driver *drv, const nv_surface *surface)
{
    return surface->fourcc == DRM_FORMAT_NV12 && drv->has_drm_info &&
           drv->presentation == NV_PRESENTATION_SAME_GPU &&
           !(surface->modifier_requested && surface->modifier == DRM_FORMAT_MOD_LINEAR) &&
           drv->drm_info.gpu_id == drv->decode_gpu_id &&
           drv->rm->profile.decoder && !drv->rm->profile.reconstruction_class;
}

int nv_va_ensure_private_nv12(nv_surface *target, const nv_layout *layout)
{
    /* Both reconstructions fit the padded NV12 allocation. Kepler stores
     * split fields in 16x16 tiles. Pascal needs a block-linear allocation
     * for the copy engine to read the NVDEC surface. Neither is exported. */
    nv_surface_alloc req = {
        .kind = RM_MEMORY_KIND_LOCAL,
        .size = layout->allocation_size,
        .alignment = 65536,
        .memory_flags = RM_MEMORY_IMAGE | RM_MEMORY_PERSISTENT |
                        RM_MEMORY_CONTIGUOUS | RM_MEMORY_IGNORE_BANK,
        .modifier = DRM_FORMAT_MOD_INVALID,
    };
    if (target->dev->profile.kind != RM_PROFILE_KEPLER) {
        req.memory_flags |= RM_MEMORY_BLOCK_LINEAR;
    }
    const rm_region *region;
    uint64_t va;
    return surface_ensure_decode(target, &req, &region, &va);
}

int nv_va_ensure_nv12(nv_driver *drv, nv_surface *surface,
                      nv_layout *layout, const rm_region **region)
{
    /* Both paths align each field separately. Keep the advertised geometry
     * independent of the padded rows and the decoder's coded dimensions. */
    bool linear = nv_va_linear_nv12(drv, surface);
    nv_layout_caps caps = drv->rm->profile.layout;
    caps.pitch_alignment = 64;
    caps.row_alignment = 32;
    caps.plane_alignment = 256;
    caps.allocation_alignment = 65536;
    uint32_t rows = (surface->height + 63u) & ~63u;
    int rc = nv_layout_select(&caps, surface->width, rows, surface->fourcc,
                              NV_SURFACE_USAGE_EXPORT, layout);
    if (rc) {
        return rc;
    }
    layout->height = surface->height;
    const nv_drm_device_info *info = &drv->drm_info;
    layout->modifier = linear ? DRM_FORMAT_MOD_LINEAR :
        DRM_FORMAT_MOD_NVIDIA_BLOCK_LINEAR_2D(0, info->sector_layout,
            info->page_kind_generation, info->generic_page_kind, 1);
    nv_surface_alloc req = {
        .kind = RM_MEMORY_KIND_LOCAL,
        .size = layout->allocation_size,
        .alignment = caps.allocation_alignment,
        .memory_flags = RM_MEMORY_IMAGE | RM_MEMORY_PERSISTENT |
                        RM_MEMORY_CONTIGUOUS | RM_MEMORY_IGNORE_BANK,
        .modifier = layout->modifier,
        .exportable = true,
    };
    uint64_t va;
    if (linear) {
        /* R470 NVIDIA EGL imports RM system memory through NVKMS. i915
         * needs the scatterlist provided by a userspace GEM object. */
        if (drv->presentation == NV_PRESENTATION_OTHER_NVIDIA) {
            req.kind = RM_MEMORY_KIND_SYSTEM;
            req.memory_flags = RM_MEMORY_NONCONTIGUOUS | RM_MEMORY_CACHED;
        } else if (drv->presentation == NV_PRESENTATION_FOREIGN) {
            req.kind = RM_MEMORY_KIND_SHARED;
            req.memory_flags = 0;
        }
        return surface_ensure_presentation(surface, &req, region, &va);
    }
    req.memory_flags |= RM_MEMORY_BLOCK_LINEAR;
    return surface_ensure_decode(surface, &req, region, &va);
}

/* Synchronous submission holds the surface lock until the GPU release. */
VAStatus nv_va_surface_wait(nv_va_surface_pool *pool, VASurfaceID id,
                            uint64_t timeout_ns, VASurfaceStatus *status)
{
    nv_surface *surface = nv_va_surface_pool_get(pool, id);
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
    VAStatus result = VA_STATUS_SUCCESS;
    if (!rc) {
        if (status) {
            *status = VASurfaceReady;
        } else if (surface->decode_failed) {
            result = VA_STATUS_ERROR_DECODING_ERROR;
        }
        pthread_mutex_unlock(&surface->lock);
    } else if (rc == EBUSY || rc == ETIMEDOUT) {
        if (status) {
            *status = VASurfaceRendering;
        } else {
            result = VA_STATUS_ERROR_TIMEDOUT;
        }
    } else {
        result = VA_STATUS_ERROR_OPERATION_FAILED;
    }
    surface_unref(surface);
    return result;
}
