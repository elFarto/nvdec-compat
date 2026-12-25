#include "presentation.h"

#include <errno.h>
#include <fcntl.h>
#include <unistd.h>

#include <drm_fourcc.h>

#include "drm/dmabuf.h"
#include "rm/video_classes.h"

void nv_presentation_init(nv_presentation_policy* policy, const rm_device* dev, nv_presentation_mode mode, const nv_drm_device_info* consumer,
                          bool split_planes) {
   const rm_profile* profile = &dev->profile;
   *policy = (nv_presentation_policy){
       .mode = mode,
       .path = NV_PRESENT_GENERIC,
       .tiled_modifier = DRM_FORMAT_MOD_LINEAR,
   };
   bool same_gpu = consumer && mode == NV_PRESENTATION_SAME_GPU && consumer->gpu_id == dev->card.gpu_id;
   bool other_nvidia = consumer && mode == NV_PRESENTATION_OTHER_NVIDIA && consumer->gpu_id != dev->card.gpu_id;
   if (mode == NV_PRESENTATION_FOREIGN || (mode == NV_PRESENTATION_OTHER_NVIDIA && !consumer) ||
       (profile->kind == RM_PROFILE_KEPLER && profile->presentation_class != GF100_MSPPP)) {
      policy->path = NV_PRESENT_LINEAR_420;
   } else if ((same_gpu || other_nvidia) && profile->decoder &&
              (!profile->reconstruction_class || profile->presentation_class == GF100_MSPPP)) {
      policy->path = NV_PRESENT_TILED_420;
      /* Split-plane export is a same-GPU Vulkan import workaround. */
      policy->split_planes = split_planes && profile->virtual_ranges && same_gpu;
      policy->tiled_modifier = DRM_FORMAT_MOD_NVIDIA_BLOCK_LINEAR_2D(0, consumer->sector_layout, consumer->page_kind_generation, consumer->generic_page_kind, 1);
   }
}

static enum nv_presentation_layout presentation_path(const nv_presentation_policy* policy, const nv_surface* surface) {
   if (!nv_format_is_yuv_semiplanar(surface->fourcc)) {
      return NV_PRESENT_GENERIC;
   }
   /* Only the same-GPU native path has a verified high-bit-depth layout.
    * Other 16-bit surfaces remain generic linear allocations. */
   if (surface->fourcc != DRM_FORMAT_NV12 && policy->path != NV_PRESENT_TILED_420) {
      return NV_PRESENT_GENERIC;
   }
   /* A generic linear allocation is fine for export-only usage. Publishing
    * one for decode would pin a destination the native path cannot fill. */
   if (policy->path == NV_PRESENT_TILED_420 && !(surface->usage & NV_SURFACE_USAGE_DECODE) && !surface_allows_modifier(surface, policy->tiled_modifier)) {
      return NV_PRESENT_GENERIC;
   }
   return policy->path;
}

int nv_presentation_default(const nv_presentation_policy* policy, const nv_surface* surface, nv_surface_alloc* out) {
   enum nv_presentation_layout path = presentation_path(policy, surface);
   uint64_t modifier = path == NV_PRESENT_TILED_420 ? policy->tiled_modifier : DRM_FORMAT_MOD_LINEAR;
   if (!surface_allows_modifier(surface, modifier)) {
      return -ENOTSUP;
   }

   nv_layout_params params = *nv_layout_default_params();
   uint32_t rows = surface->height;
   if (path != NV_PRESENT_GENERIC || surface->fourcc == DRM_FORMAT_NV12) {
      /* Pad both fields independently, preserving the advertised extent. */
      params.pitch_alignment = 64;
      params.row_alignment = 32;
      params.plane_alignment = 256;
      params.allocation_alignment = 65536;
      rows = (rows + 63u) & ~63u;
   }
   nv_surface_alloc req = {
       .kind = RM_MEMORY_KIND_LOCAL,
       .alignment = params.allocation_alignment,
       .memory_flags = RM_MEMORY_IMAGE | RM_MEMORY_PERSISTENT | RM_MEMORY_CONTIGUOUS | RM_MEMORY_IGNORE_BANK,
       .exportable = true,
   };
   int rc = nv_layout_build(&params, surface->width, rows, surface->fourcc, &req.layout);
   if (rc) {
      return rc;
   }
   req.layout.height = surface->height;
   req.layout.modifier = modifier;
   if (req.layout.allocation_size > UINT32_MAX - 0xffffu) {
      return -EOVERFLOW;
   }
   req.layout.allocation_size = (req.layout.allocation_size + 0xffffu) & ~0xffffull;
   if (path == NV_PRESENT_TILED_420) {
      req.layout.image_kind = NV_IMAGE_BLOCK_LINEAR;
      req.layout.gob_height = (uint8_t)(modifier & 0xf);
      req.split_planes = policy->split_planes;
   }
   if (policy->mode == NV_PRESENTATION_OTHER_NVIDIA) {
      /* Both NVIDIA GPUs share the block-linear modifier, but local VRAM
       * cannot be imported across this pair. The producer writes the
       * block-linear layout into RM system memory and the consumer's EGL
       * imports it with the same modifier. RM rejects the block-linear
       * allocation format on system memory, so use normal system flags. */
      req.kind = RM_MEMORY_KIND_SYSTEM;
      req.memory_flags = RM_MEMORY_NONCONTIGUOUS | RM_MEMORY_CACHED;
   } else if (path == NV_PRESENT_TILED_420) {
      req.memory_flags |= RM_MEMORY_BLOCK_LINEAR;
   } else if (path == NV_PRESENT_LINEAR_420 && policy->mode == NV_PRESENTATION_FOREIGN) {
      /* i915 needs the scatterlist provided by a userspace GEM object. */
      req.kind = RM_MEMORY_KIND_SHARED;
      req.memory_flags = 0;
   }
   *out = req;
   return 0;
}

void nv_presentation_surface_usage(const nv_presentation_policy* policy, nv_surface_desc* desc) {
   if (!policy || !desc) {
      return;
   }
   nv_surface surface = {
       .fourcc = desc->fourcc,
       .width = desc->width,
       .height = desc->height,
       .modifiers = (uint64_t*)desc->modifiers,
       .modifier_count = desc->modifier_count,
   };
   nv_surface_alloc alloc;
   if (nv_presentation_default(policy, &surface, &alloc)) {
      return;
   }
   if (alloc.kind != RM_MEMORY_KIND_LOCAL || alloc.layout.image_kind != NV_IMAGE_BLOCK_LINEAR) {
      /* Only local block-linear presentation storage can be shared directly
       * with the decoder. Other placements require a conversion copy. */
      desc->usage &= ~(NV_SURFACE_USAGE_DECODE | NV_SURFACE_USAGE_REFERENCE);
   }
}

uint32_t nv_presentation_chroma(const nv_presentation_policy* policy, const nv_layout* layout) {
   /* NVIDIA EGL needs RG88/RG1616 for tiled 4:2:0 and R470 linear output.
    * Mesa imports the same linear chroma plane as GR88/GR1616. */
   const nv_format* format = nv_format_find(layout->fourcc);
   bool wide = format && format->container_bits > 8;
   bool nvidia = fourcc_mod_is_vendor(layout->modifier, NVIDIA) ||
                 (!wide && policy->path == NV_PRESENT_LINEAR_420 && policy->mode != NV_PRESENTATION_FOREIGN);
   if (wide) {
      return nvidia ? DRM_FORMAT_RG1616 : DRM_FORMAT_GR1616;
   }
   return nvidia ? DRM_FORMAT_RG88 : DRM_FORMAT_GR88;
}

static int export_object(nv_surface_object* obj, int drm_fd, uint32_t pitch, bool tiled) {
   rm_memory* memory = obj->memory;
   if (memory->shared) {
      return nv_drm_export_shared(drm_fd, memory->shared, memory->size, &obj->prime_fd);
   }
   int rm_fd;
   int rc = rm_memory_export_fd(memory, &rm_fd);
   if (rc) {
      return rc;
   }
   rc = nv_drm_export_memory(drm_fd, rm_fd, memory->size, pitch, tiled, memory->dev->driver.major, &obj->prime_fd);
   close(rm_fd);
   return rc;
}

int nv_presentation_export_locked(nv_surface_storage* storage, int drm_fd, nv_layout* layout, nv_export_object* objects) {
   if (!storage || !storage->spec.exportable) {
      return -EINVAL;
   }
   bool tiled = storage->spec.layout.image_kind == NV_IMAGE_BLOCK_LINEAR;
   uint32_t count = storage->spec.split_planes ? 2 : 1;
   for (uint32_t i = 0; i < count; ++i) {
      nv_surface_object* obj = &storage->objects[i];
      /* Re-registering the same pages would create independent reservations. */
      if (obj->prime_fd < 0) {
         int rc = export_object(obj, drm_fd, layout->planes[i].pitch, tiled);
         if (rc) {
            return rc;
         }
      }
   }
   for (uint32_t i = 0; i < count; ++i) {
      const nv_surface_object* obj = &storage->objects[i];
      int fd = fcntl(obj->prime_fd, F_DUPFD_CLOEXEC, 0);
      if (fd < 0) {
         int rc = -errno;
         while (i) {
            close(objects[--i].fd);
         }
         return rc;
      }
      objects[i] = (nv_export_object){.fd = fd, .size = obj->memory->size};
   }
   if (storage->spec.split_planes) {
      layout->object_count = count;
      layout->planes[1].object_index = 1;
      layout->planes[1].offset = 0;
   }
   return 0;
}
