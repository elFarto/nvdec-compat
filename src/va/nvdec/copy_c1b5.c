#include "copy_c1b5.h"
#include "nvdec.h"

#include <class/cl2080.h>
#include <class/clb0b5sw.h>
#include <classes/dma-copy/cla0b5.h>
#include <classes/dma-copy/clc1b5.h>
#include <classes/dma-copy/clcab5.h>
#include <drm_fourcc.h>
#include <errno.h>

enum { COPY_SUBCHANNEL = 4 };

_Static_assert(NVA0B5_SET_SRC_BLOCK_SIZE == NVC1B5_SET_SRC_BLOCK_SIZE && NVC1B5_SET_SRC_BLOCK_SIZE == NVCAB5_SET_SRC_BLOCK_SIZE, "copy block method");
_Static_assert(NVA0B5_OFFSET_IN_UPPER == NVC1B5_OFFSET_IN_UPPER && NVC1B5_OFFSET_IN_UPPER == NVCAB5_OFFSET_IN_UPPER, "copy address method");
_Static_assert(NVA0B5_SET_SEMAPHORE_A == NVC1B5_SET_SEMAPHORE_A && NVC1B5_SET_SEMAPHORE_A == NVCAB5_SET_SEMAPHORE_A, "copy semaphore method");
_Static_assert(NVA0B5_LAUNCH_DMA == NVC1B5_LAUNCH_DMA && NVC1B5_LAUNCH_DMA == NVCAB5_LAUNCH_DMA, "copy launch method");
_Static_assert(DRF_DEF(A0B5, _SET_SRC_BLOCK_SIZE, _HEIGHT, _TWO_GOBS) == DRF_DEF(C1B5, _SET_SRC_BLOCK_SIZE, _HEIGHT, _TWO_GOBS) &&
                   DRF_DEF(C1B5, _SET_SRC_BLOCK_SIZE, _HEIGHT, _TWO_GOBS) == DRF_DEF(CAB5, _SET_SRC_BLOCK_SIZE, _HEIGHT, _TWO_GOBS),
               "copy block height");
_Static_assert(DRF_DEF(A0B5, _SET_SRC_BLOCK_SIZE, _GOB_HEIGHT, _GOB_HEIGHT_FERMI_8) ==
                       DRF_DEF(C1B5, _SET_SRC_BLOCK_SIZE, _GOB_HEIGHT, _GOB_HEIGHT_FERMI_8) &&
                   DRF_DEF(C1B5, _SET_SRC_BLOCK_SIZE, _GOB_HEIGHT, _GOB_HEIGHT_FERMI_8) ==
                       DRF_DEF(CAB5, _SET_SRC_BLOCK_SIZE, _GOB_HEIGHT, _GOB_HEIGHT_FERMI_8),
               "copy GOB height");
_Static_assert(DRF_DEF(CAB5, _SET_SRC_BLOCK_SIZE, _KIND_BPP, _BL_32) == 0, "CAB5 32bpp block kind");
_Static_assert(DRF_DEF(A0B5, _LAUNCH_DMA, _DATA_TRANSFER_TYPE, _NON_PIPELINED) ==
                       DRF_DEF(C1B5, _LAUNCH_DMA, _DATA_TRANSFER_TYPE, _NON_PIPELINED) &&
                   DRF_DEF(C1B5, _LAUNCH_DMA, _DATA_TRANSFER_TYPE, _NON_PIPELINED) ==
                       DRF_DEF(CAB5, _LAUNCH_DMA, _DATA_TRANSFER_TYPE, _NON_PIPELINED),
               "copy transfer type");
_Static_assert(DRF_DEF(A0B5, _LAUNCH_DMA, _FLUSH_ENABLE, _TRUE) == DRF_DEF(C1B5, _LAUNCH_DMA, _FLUSH_ENABLE, _TRUE) &&
                   DRF_DEF(C1B5, _LAUNCH_DMA, _FLUSH_ENABLE, _TRUE) == DRF_DEF(CAB5, _LAUNCH_DMA, _FLUSH_ENABLE, _TRUE),
               "copy flush");
_Static_assert(DRF_DEF(A0B5, _LAUNCH_DMA, _SEMAPHORE_TYPE, _NONE) == DRF_DEF(C1B5, _LAUNCH_DMA, _SEMAPHORE_TYPE, _NONE) &&
                   DRF_DEF(C1B5, _LAUNCH_DMA, _SEMAPHORE_TYPE, _NONE) == DRF_DEF(CAB5, _LAUNCH_DMA, _SEMAPHORE_TYPE, _NONE),
               "copy no semaphore");
_Static_assert(DRF_DEF(A0B5, _LAUNCH_DMA, _SEMAPHORE_TYPE, _RELEASE_ONE_WORD_SEMAPHORE) ==
                       DRF_DEF(C1B5, _LAUNCH_DMA, _SEMAPHORE_TYPE, _RELEASE_ONE_WORD_SEMAPHORE) &&
                   DRF_DEF(C1B5, _LAUNCH_DMA, _SEMAPHORE_TYPE, _RELEASE_ONE_WORD_SEMAPHORE) ==
                       DRF_DEF(CAB5, _LAUNCH_DMA, _SEMAPHORE_TYPE, _RELEASE_ONE_WORD_SEMAPHORE),
               "copy release semaphore");
_Static_assert(DRF_DEF(A0B5, _LAUNCH_DMA, _SRC_MEMORY_LAYOUT, _BLOCKLINEAR) ==
                       DRF_DEF(C1B5, _LAUNCH_DMA, _SRC_MEMORY_LAYOUT, _BLOCKLINEAR) &&
                   DRF_DEF(C1B5, _LAUNCH_DMA, _SRC_MEMORY_LAYOUT, _BLOCKLINEAR) ==
                       DRF_DEF(CAB5, _LAUNCH_DMA, _SRC_MEMORY_LAYOUT, _BLOCKLINEAR),
               "copy source layout");
_Static_assert(DRF_DEF(A0B5, _LAUNCH_DMA, _DST_MEMORY_LAYOUT, _PITCH) == DRF_DEF(C1B5, _LAUNCH_DMA, _DST_MEMORY_LAYOUT, _PITCH) &&
                   DRF_DEF(C1B5, _LAUNCH_DMA, _DST_MEMORY_LAYOUT, _PITCH) == DRF_DEF(CAB5, _LAUNCH_DMA, _DST_MEMORY_LAYOUT, _PITCH),
               "copy destination layout");
_Static_assert(DRF_DEF(A0B5, _LAUNCH_DMA, _MULTI_LINE_ENABLE, _TRUE) == DRF_DEF(C1B5, _LAUNCH_DMA, _MULTI_LINE_ENABLE, _TRUE) &&
                   DRF_DEF(C1B5, _LAUNCH_DMA, _MULTI_LINE_ENABLE, _TRUE) == DRF_DEF(CAB5, _LAUNCH_DMA, _MULTI_LINE_ENABLE, _TRUE),
               "copy multi-line");

bool nv_copy_class_supported(uint32_t copy_class) {
   return copy_class == KEPLER_DMA_COPY_A || copy_class == PASCAL_DMA_COPY_B || copy_class == BLACKWELL_DMA_COPY_B;
}

/* Local, system and shared pitch-linear destinations share this transfer. */
bool c1b5_supports_nv12(const rm_profile* profile, const nv_surface_alloc* dst) {
   return nv_copy_class_supported(profile->copy_class) &&
          (dst->kind == RM_MEMORY_KIND_LOCAL || dst->kind == RM_MEMORY_KIND_SYSTEM || dst->kind == RM_MEMORY_KIND_SHARED) &&
          dst->image_kind == NV_IMAGE_LINEAR && !(dst->memory_flags & RM_MEMORY_BLOCK_LINEAR) && dst->layout.modifier == DRM_FORMAT_MOD_LINEAR &&
          dst->layout.fourcc == DRM_FORMAT_NV12;
}

static int c1b5_open_copy(nv_decoder* dec) {
   const rm_profile* profile = &dec->dev->profile;
   if (!nv_copy_class_supported(profile->copy_class) || !profile->copy_engine) {
      return -ENOTSUP;
   }
   nv_channel_desc desc = {.engine_type = profile->copy_engine};
   nv_channel* channel;
   int rc = channel_create(&channel, dec->dev, &desc);
   if (rc) {
      return rc;
   }
   if (profile->copy_class == KEPLER_DMA_COPY_A) {
      /* R470 accepts A0B5 with no allocation parameters. */
      rc = channel_set_engine(channel, COPY_SUBCHANNEL, profile->copy_class, NULL, 0, NULL);
   } else {
      NVB0B5_ALLOCATION_PARAMETERS params = {
          .version = NVB0B5_ALLOCATION_PARAMETERS_VERSION_1,
          .engineType = desc.engine_type,
      };
      rc = channel_set_engine(channel, COPY_SUBCHANNEL, profile->copy_class, &params, sizeof params, NULL);
   }
   if (rc) {
      channel_destroy(channel);
      return rc;
   }
   dec->present = channel;
   return 0;
}

static int copy_image(nv_cmd_writer* writer, uint32_t copy_class, const nv_image_view* source, const nv_image_view* dst_image, uint64_t done, uint32_t value,
                      bool last) {
   /* The UV plane starts at a two-GOB block-row boundary. With identical
    * pitch and padding in both allocations one launch covers both planes. */
   const nv_layout* layout = dst_image->layout;
   if (!layout || !source->layout || !nv_layout_same_geometry(source->layout, layout)) {
      return -EINVAL;
   }
   const nv_plane *y = &layout->planes[0], *uv = &layout->planes[1];
   uint32_t pitch = y->pitch;
   if (!dst_image->size || layout->fourcc != DRM_FORMAT_NV12 || layout->modifier != DRM_FORMAT_MOD_LINEAR || layout->plane_count != 2 || !pitch ||
       (pitch & 63) || y->offset || (y->padded_rows & 15) || uv->pitch != pitch || uv->offset != (uint64_t)pitch * y->padded_rows) {
      return -EINVAL;
   }
   uint32_t rows = y->padded_rows + (layout->height + 1) / 2;
   uint64_t bytes = (uint64_t)pitch * rows;
   if (bytes > source->size || bytes > dst_image->size) {
      return -EOVERFLOW;
   }

   if (!nv_copy_class_supported(copy_class)) {
      return -ENOTSUP;
   }
   uint64_t src = source->va;
   uint64_t dst = dst_image->va;
   const uint32_t block[] = {
       DRF_DEF(C1B5, _SET_SRC_BLOCK_SIZE, _HEIGHT, _TWO_GOBS) | DRF_DEF(C1B5, _SET_SRC_BLOCK_SIZE, _GOB_HEIGHT, _GOB_HEIGHT_FERMI_8), pitch, rows, 1, 0, 0,
   };
   const uint32_t transfer[] = {
       src >> 32, (uint32_t)src, dst >> 32, (uint32_t)dst, pitch, pitch, pitch, rows,
   };
   const uint32_t release[] = {done >> 32, (uint32_t)done, value};
   const uint32_t launch =
       DRF_DEF(C1B5, _LAUNCH_DMA, _DATA_TRANSFER_TYPE, _NON_PIPELINED) | DRF_DEF(C1B5, _LAUNCH_DMA, _FLUSH_ENABLE, _TRUE) |
       (last ? DRF_DEF(C1B5, _LAUNCH_DMA, _SEMAPHORE_TYPE, _RELEASE_ONE_WORD_SEMAPHORE) : DRF_DEF(C1B5, _LAUNCH_DMA, _SEMAPHORE_TYPE, _NONE)) |
       DRF_DEF(C1B5, _LAUNCH_DMA, _SRC_MEMORY_LAYOUT, _BLOCKLINEAR) | DRF_DEF(C1B5, _LAUNCH_DMA, _DST_MEMORY_LAYOUT, _PITCH) |
       DRF_DEF(C1B5, _LAUNCH_DMA, _MULTI_LINE_ENABLE, _TRUE);
   int rc = channel_write_packet(writer, COPY_SUBCHANNEL, NVC1B5_SET_SRC_BLOCK_SIZE, block, 6);
   if (!rc) {
      rc = channel_write_packet(writer, COPY_SUBCHANNEL, NVC1B5_OFFSET_IN_UPPER, transfer, 8);
   }
   if (!rc && last) {
      rc = channel_write_packet(writer, COPY_SUBCHANNEL, NVC1B5_SET_SEMAPHORE_A, release, 3);
   }
   if (!rc) {
      rc = channel_write_packet(writer, COPY_SUBCHANNEL, NVC1B5_LAUNCH_DMA, &launch, 1);
   }
   return rc;
}

int c1b5_prepare_copy(nv_decoder* dec, nv_cmd_writer* writer, const nv_bindings* bindings, uint32_t value) {
   int rc;
   if (!dec->present) {
      rc = c1b5_open_copy(dec);
      if (rc) {
         return rc;
      }
   }
   uint64_t ready, done;
   rc = rm_semaphore_address(dec->done, NVDEC_DECODED, &ready);
   if (!rc) {
      rc = rm_semaphore_address(dec->done, NVDEC_COPIED, &done);
   }
   if (rc) {
      return rc;
   }
   rc = channel_encode_semaphore(dec->present, writer, 0, dec->present->ops->host_semaphore, NV_SEM_ACQUIRE, ready, value);
   if (rc) {
      return rc;
   }

   /* One acquire covers both outputs. Only the last copy signals completion. */
   uint32_t copy_class = dec->dev->profile.copy_class;
   bool copy_display = bindings->output == NV_OUTPUT_COPY;
   if (bindings->clean_output == NV_OUTPUT_COPY) {
      rc = copy_image(writer, copy_class, &bindings->target, &bindings->clean_presentation, done, value, !copy_display);
   }
   if (!rc && copy_display) {
      const nv_image_view* source = bindings->display.size ? &bindings->display : &bindings->target;
      rc = copy_image(writer, copy_class, source, &bindings->presentation, done, value, true);
   }
   return rc;
}
