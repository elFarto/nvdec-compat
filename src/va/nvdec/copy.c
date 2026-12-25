#include "copy.h"

#include <class/cl2080.h>
#include <class/clb0b5sw.h>
#include <classes/dma-copy/cla0b5.h>
#include <classes/dma-copy/clc1b5.h>
#include <classes/dma-copy/clcab5.h>
#include <drm_fourcc.h>
#include <errno.h>
#include <string.h>

#include "video/surface.h"

enum { COPY_SUBCHANNEL = 4 };

_Static_assert(NVA0B5_SET_SRC_BLOCK_SIZE == NVC1B5_SET_SRC_BLOCK_SIZE && NVC1B5_SET_SRC_BLOCK_SIZE == NVCAB5_SET_SRC_BLOCK_SIZE, "source block method");
_Static_assert(NVA0B5_SET_DST_BLOCK_SIZE == NVC1B5_SET_DST_BLOCK_SIZE && NVC1B5_SET_DST_BLOCK_SIZE == NVCAB5_SET_DST_BLOCK_SIZE, "destination block method");
_Static_assert(NVA0B5_OFFSET_IN_UPPER == NVC1B5_OFFSET_IN_UPPER && NVC1B5_OFFSET_IN_UPPER == NVCAB5_OFFSET_IN_UPPER, "address method");
_Static_assert(NVA0B5_SET_SEMAPHORE_A == NVC1B5_SET_SEMAPHORE_A && NVC1B5_SET_SEMAPHORE_A == NVCAB5_SET_SEMAPHORE_A, "semaphore method");
_Static_assert(NVA0B5_LAUNCH_DMA == NVC1B5_LAUNCH_DMA && NVC1B5_LAUNCH_DMA == NVCAB5_LAUNCH_DMA, "launch method");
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

bool nv_copy_supports_nv12(const rm_profile* profile, const nv_surface_alloc* dst) {
   if (!profile || !dst || !nv_copy_class_supported(profile->copy_class) || dst->layout.fourcc != DRM_FORMAT_NV12 ||
       (dst->kind != RM_MEMORY_KIND_LOCAL && dst->kind != RM_MEMORY_KIND_SYSTEM && dst->kind != RM_MEMORY_KIND_SHARED)) {
      return false;
   }
   if (dst->layout.image_kind == NV_IMAGE_BLOCK_LINEAR) {
      if (dst->kind == RM_MEMORY_KIND_SYSTEM) {
         return true;
      }
      return dst->kind == RM_MEMORY_KIND_LOCAL && (dst->memory_flags & RM_MEMORY_BLOCK_LINEAR);
   }
   return dst->layout.image_kind == NV_IMAGE_LINEAR && !(dst->memory_flags & RM_MEMORY_BLOCK_LINEAR) && dst->layout.modifier == DRM_FORMAT_MOD_LINEAR;
}

static uint32_t ceil_div(uint32_t value, uint32_t divisor) {
   return (uint32_t)(((uint64_t)value + divisor - 1) / divisor);
}

static int write_method(nv_cmd_writer* writer, uint32_t method, uint32_t value) {
   return channel_write_packet(writer, COPY_SUBCHANNEL, method, &value, 1);
}

static int write_values(nv_cmd_writer* writer, uint32_t method, const uint32_t* values, uint32_t count) {
   return channel_write_packet(writer, COPY_SUBCHANNEL, method, values, count);
}

static uint32_t block_bpp_kind(const rm_profile* profile, unsigned plane_bpp) {
   if (profile->copy_class != BLACKWELL_DMA_COPY_B) {
      return 0;
   }
   unsigned kind;
   switch (plane_bpp) {
      case 1:
         kind = DRF_DEF(CAB5, _SET_SRC_BLOCK_SIZE, _KIND_BPP, _BL_8);
         break;
      case 2:
         kind = DRF_DEF(CAB5, _SET_SRC_BLOCK_SIZE, _KIND_BPP, _BL_16);
         break;
      case 3:
         kind = DRF_DEF(CAB5, _SET_SRC_BLOCK_SIZE, _KIND_BPP, _BL_24);
         break;
      case 4:
         kind = DRF_DEF(CAB5, _SET_SRC_BLOCK_SIZE, _KIND_BPP, _BL_32);
         break;
      default:
         return UINT32_MAX;
   }
   return kind;
}

static bool has_separate_origin(const rm_profile* profile) {
   return profile->copy_class == PASCAL_DMA_COPY_B || profile->copy_class == BLACKWELL_DMA_COPY_B;
}

static int write_block(const rm_profile* profile, nv_cmd_writer* writer, bool destination, const nv_layout* layout,
                       const nv_plane* plane, uint32_t plane_height, uint32_t origin_x, uint32_t origin_y, unsigned plane_bpp) {
   uint32_t kind = block_bpp_kind(profile, plane_bpp);
   if (kind == UINT32_MAX) {
      return -ENOTSUP;
   }
   uint32_t block = DRF_DEF(C1B5, _SET_SRC_BLOCK_SIZE, _WIDTH, _ONE_GOB) |
                    DRF_NUM(C1B5, _SET_SRC_BLOCK_SIZE, _HEIGHT, layout->gob_height) |
                    DRF_DEF(C1B5, _SET_SRC_BLOCK_SIZE, _GOB_HEIGHT, _GOB_HEIGHT_FERMI_8);
   if (profile->copy_class == BLACKWELL_DMA_COPY_B) {
      block |= kind;
   }
   uint32_t method = destination ? NVC1B5_SET_DST_BLOCK_SIZE : NVC1B5_SET_SRC_BLOCK_SIZE;
   uint32_t origin_x_method = destination ? NVC1B5_DST_ORIGIN_X : NVC1B5_SRC_ORIGIN_X;

   /* Block-linear surface setup: block width uses the row stride in bytes
    * (the copy engine has no separate tile-width field), while the actual
    * copied width/height are LINE_LENGTH_IN/LINE_COUNT below. */
   if (has_separate_origin(profile)) {
      const uint32_t block_words[] = {block, plane->pitch, plane_height, 1, 0};
      int rc = write_values(writer, method, block_words, 5);
      if (!rc) {
         const uint32_t origins[] = {origin_x, origin_y};
         rc = write_values(writer, origin_x_method, origins, 2);
      }
      return rc;
   }
   if (origin_x > UINT16_MAX || origin_y > UINT16_MAX) {
      return -EOVERFLOW;
   }
   const uint32_t block_words[] = {
       block,
       plane->pitch,
       plane_height,
       1,
       0,
       (origin_x & 0xffffu) | ((origin_y & 0xffffu) << 16),
   };
   return write_values(writer, method, block_words, 6);
}

static int copy_plane(const rm_profile* profile, nv_cmd_writer* writer, const nv_image_view* src, const nv_image_view* dst,
                      const nv_format* format, uint32_t plane_index, nv_rect rect, uint64_t done, uint32_t value, bool release) {
   const nv_plane_format* pf = &format->planes[plane_index];
   const nv_plane* src_plane = &src->layout->planes[plane_index];
   const nv_plane* dst_plane = &dst->layout->planes[plane_index];
   if (!src_plane->pitch || !dst_plane->pitch || (rect.x % pf->x_divisor) || (rect.y % pf->y_divisor)) {
      return -EINVAL;
   }
   unsigned bpp = (unsigned)pf->channels * pf->bytes_per_channel;
   if (!bpp || bpp > 4) {
      return -ENOTSUP;
   }
   uint32_t row_bytes = ceil_div(rect.width, pf->x_divisor) * bpp;
   uint32_t rows = ceil_div(rect.height, pf->y_divisor);
   uint32_t sx = rect.x / pf->x_divisor;
   uint32_t sy = rect.y / pf->y_divisor;
   if (!row_bytes || !rows || row_bytes > src_plane->pitch || row_bytes > dst_plane->pitch || sy + rows > src_plane->padded_rows ||
       rows > dst_plane->padded_rows) {
      return -EINVAL;
   }
   if (src_plane->offset > src->size || dst_plane->offset > dst->size ||
       (uint64_t)src_plane->padded_rows * src_plane->pitch > src->size - src_plane->offset ||
       (uint64_t)dst_plane->padded_rows * dst_plane->pitch > dst->size - dst_plane->offset) {
      return -EOVERFLOW;
   }

   bool src_block = src->layout->image_kind == NV_IMAGE_BLOCK_LINEAR;
   bool dst_block = dst->layout->image_kind == NV_IMAGE_BLOCK_LINEAR;
   uint64_t src_addr = src->va + src_plane->offset;
   uint64_t dst_addr = dst->va + dst_plane->offset;
   uint32_t origin_x = sx * bpp;
   uint32_t origin_y = sy;
   if (!src_block) {
      src_addr += (uint64_t)sy * src_plane->pitch + origin_x;
      origin_x = 0;
      origin_y = 0;
   }
   /* The destination rectangle is always anchored at (0,0). */
   if ((src_addr >> 40) || (dst_addr >> 40)) {
      return -EOVERFLOW;
   }
   if (release && (done & 3)) {
      return -EINVAL;
   }

   int rc = 0;
   /* SET_SRC/DST_WIDTH/HEIGHT describe the block-linear surface extent;
    * LINE_LENGTH_IN/LINE_COUNT below describe the actual copied rectangle. */
   if (src_block) {
      rc = write_block(profile, writer, false, src->layout, src_plane, src_plane->padded_rows, origin_x, origin_y, bpp);
   }
   if (!rc && dst_block) {
      rc = write_block(profile, writer, true, dst->layout, dst_plane, dst_plane->padded_rows, 0, 0, bpp);
   }
   if (rc) {
      return rc;
   }

   /* PITCH_IN/PITCH_OUT come from each layout independently; LINE_LENGTH_IN
    * and LINE_COUNT describe the source rectangle being copied. */
   const uint32_t transfer[] = {
       (uint32_t)(src_addr >> 32),
       (uint32_t)src_addr,
       (uint32_t)(dst_addr >> 32),
       (uint32_t)dst_addr,
       src_plane->pitch,
       dst_plane->pitch,
       row_bytes,
       rows,
   };
   rc = write_values(writer, NVC1B5_OFFSET_IN_UPPER, transfer, sizeof transfer / sizeof *transfer);
   if (rc) {
      return rc;
   }
   if (release) {
      const uint32_t semaphore[] = {(uint32_t)(done >> 32), (uint32_t)done, value};
      rc = write_values(writer, NVC1B5_SET_SEMAPHORE_A, semaphore, sizeof semaphore / sizeof *semaphore);
      if (rc) {
         return rc;
      }
   }
   uint32_t launch = DRF_DEF(C1B5, _LAUNCH_DMA, _DATA_TRANSFER_TYPE, _NON_PIPELINED) | DRF_DEF(C1B5, _LAUNCH_DMA, _FLUSH_ENABLE, _TRUE) |
                     (release ? DRF_DEF(C1B5, _LAUNCH_DMA, _SEMAPHORE_TYPE, _RELEASE_ONE_WORD_SEMAPHORE)
                              : DRF_DEF(C1B5, _LAUNCH_DMA, _SEMAPHORE_TYPE, _NONE)) |
                     DRF_DEF(C1B5, _LAUNCH_DMA, _MULTI_LINE_ENABLE, _TRUE);
   launch |= src_block ? DRF_DEF(C1B5, _LAUNCH_DMA, _SRC_MEMORY_LAYOUT, _BLOCKLINEAR)
                       : DRF_DEF(C1B5, _LAUNCH_DMA, _SRC_MEMORY_LAYOUT, _PITCH);
   launch |= dst_block ? DRF_DEF(C1B5, _LAUNCH_DMA, _DST_MEMORY_LAYOUT, _BLOCKLINEAR)
                       : DRF_DEF(C1B5, _LAUNCH_DMA, _DST_MEMORY_LAYOUT, _PITCH);
   return write_method(writer, NVC1B5_LAUNCH_DMA, launch);
}

int nv_copy_encode_regions(const rm_profile* profile, nv_cmd_writer* writer, const nv_copy_region* regions, unsigned count,
                           uint64_t done_address, uint32_t done_value, bool release_at_end) {
   if (!profile || !writer || !regions || !count) {
      return -EINVAL;
   }
   if (!nv_copy_class_supported(profile->copy_class)) {
      return -ENOTSUP;
   }
   if (release_at_end && (done_address & 3)) {
      return -EINVAL;
   }
   for (unsigned i = 0; i < count; ++i) {
      const nv_copy_region* region = &regions[i];
      const nv_image_view* src = region->src;
      const nv_image_view* dst = region->dst;
      if (!src || !dst || !src->layout || !dst->layout) {
         return -EINVAL;
      }
      const nv_layout* src_layout = src->layout;
      const nv_layout* dst_layout = dst->layout;
      if (!nv_layout_valid(src_layout) || !nv_layout_valid(dst_layout) || src_layout->fourcc != dst_layout->fourcc ||
          src_layout->plane_count != dst_layout->plane_count || src_layout->image_kind == NV_IMAGE_MSPDEC_FIELDS ||
          dst_layout->image_kind == NV_IMAGE_MSPDEC_FIELDS) {
         return -EINVAL;
      }
      const nv_format* format = nv_format_find(src_layout->fourcc);
      if (!format || format->plane_count != src_layout->plane_count) {
         return -ENOTSUP;
      }
      nv_rect rect = region->rect;
      if (!rect.width || !rect.height || (uint64_t)rect.x + rect.width > src_layout->width ||
          (uint64_t)rect.y + rect.height > src_layout->height || !nv_layout_covers(dst_layout, rect.width, rect.height)) {
         return -EINVAL;
      }
      for (uint32_t p = 0; p < format->plane_count; ++p) {
         bool release = release_at_end && i + 1 == count && p + 1 == format->plane_count;
         int rc = copy_plane(profile, writer, src, dst, format, p, rect, done_address, done_value, release);
         if (rc) {
            return rc;
         }
      }
   }
   return 0;
}

int nv_copy_init(nv_copy_context* ctx, rm_device* dev) {
   if (!ctx || !dev) {
      return -EINVAL;
   }
   memset(ctx, 0, sizeof *ctx);
   int rc = pthread_mutex_init(&ctx->lock, NULL);
   if (rc) {
      return -rc;
   }
   ctx->dev = dev;
   return 0;
}

static int copy_open(nv_copy_context* ctx) {
   const rm_profile* profile = &ctx->dev->profile;
   if (!nv_copy_class_supported(profile->copy_class) || !profile->copy_engine) {
      return -ENOTSUP;
   }
   nv_channel_desc desc = {.engine_type = profile->copy_engine};
   int rc = channel_create(&ctx->channel, ctx->dev, &desc);
   if (rc) {
      return rc;
   }
   if (profile->copy_class == KEPLER_DMA_COPY_A) {
      /* R470 accepts A0B5 with no allocation parameters. */
      rc = channel_set_engine(ctx->channel, COPY_SUBCHANNEL, profile->copy_class, NULL, 0, NULL);
   } else {
      NVB0B5_ALLOCATION_PARAMETERS params = {
          .version = NVB0B5_ALLOCATION_PARAMETERS_VERSION_1,
          .engineType = desc.engine_type,
      };
      rc = channel_set_engine(ctx->channel, COPY_SUBCHANNEL, profile->copy_class, &params, sizeof params, NULL);
   }
   if (!rc) {
      rc = rm_semaphore_create(&ctx->timeline, ctx->dev, 1);
   }
   if (rc) {
      if (ctx->channel) {
         channel_destroy(ctx->channel);
         ctx->channel = NULL;
      }
      if (ctx->timeline) {
         rm_semaphore_destroy(ctx->timeline);
         ctx->timeline = NULL;
      }
   }
   return rc;
}

void nv_copy_close(nv_copy_context* ctx) {
   if (!ctx) {
      return;
   }
   pthread_mutex_lock(&ctx->lock);
   if (ctx->channel) {
      channel_destroy(ctx->channel);
      ctx->channel = NULL;
   }
   if (ctx->timeline) {
      rm_semaphore_destroy(ctx->timeline);
      ctx->timeline = NULL;
   }
   ctx->sequence = 0;
   pthread_mutex_unlock(&ctx->lock);
   pthread_mutex_destroy(&ctx->lock);
   ctx->dev = NULL;
}

int nv_copy_reserve_fence(nv_copy_context* ctx, nv_fence* fence) {
   if (!ctx || !ctx->dev || !fence) {
      return -EINVAL;
   }
   pthread_mutex_lock(&ctx->lock);
   int rc = 0;
   if (ctx->quarantined) {
      rc = -EIO;
   } else if (!ctx->channel) {
      rc = copy_open(ctx);
   }
   if (!rc && !nv_copy_class_supported(ctx->dev->profile.copy_class)) {
      rc = -ENOTSUP;
   }
   if (!rc) {
      uint32_t next = ctx->sequence + 1;
      if (!next) {
         next = 1;
      }
      rc = nv_fence_assign(fence, ctx->timeline, 0, next);
      if (!rc) {
         ctx->sequence = next;
      }
   }
   pthread_mutex_unlock(&ctx->lock);
   return rc;
}

int nv_copy_submit(nv_copy_context* ctx, const nv_copy_region* regions, unsigned count, const nv_fence* wait,
                   const nv_fence* done) {
   if (!ctx || !ctx->dev || !regions || !count || count > NV_COPY_MAX_REGIONS || !nv_fence_valid(done) ||
       (wait && !nv_fence_valid(wait))) {
      return -EINVAL;
   }
   pthread_mutex_lock(&ctx->lock);
   if (ctx->quarantined) {
      pthread_mutex_unlock(&ctx->lock);
      return -EIO;
   }
   int rc = 0;
   if (!ctx->channel) {
      rc = copy_open(ctx);
   }
   if (rc || !nv_copy_class_supported(ctx->dev->profile.copy_class)) {
      pthread_mutex_unlock(&ctx->lock);
      return rc ? rc : -ENOTSUP;
   }
   uint64_t wait_address = 0, done_address = 0;
   if (!rc && wait) {
      rc = nv_fence_address(wait, &wait_address);
   }
   if (!rc) {
      rc = nv_fence_address(done, &done_address);
   }
   uint32_t words[512];
   nv_cmd_writer writer;
   channel_writer_init(&writer, words, sizeof words / sizeof *words);
   if (!rc && wait) {
      rc = channel_encode_semaphore(ctx->channel, &writer, 0, ctx->channel->ops->host_semaphore, NV_SEM_ACQUIRE, wait_address, wait->value);
   }
   if (!rc) {
      rc = nv_copy_encode_regions(&ctx->dev->profile, &writer, regions, count, done_address, done->value, true);
   }
   if (!rc) {
      rc = channel_submit(ctx->channel, writer.words, writer.count);
   }
   pthread_mutex_unlock(&ctx->lock);
   return rc;
}

int nv_copy_cancel(nv_copy_context* ctx) {
   if (!ctx) {
      return -EINVAL;
   }
   pthread_mutex_lock(&ctx->lock);
   int rc = 0;
   if (ctx->channel) {
      rc = channel_stop(ctx->channel, true);
      if (rc) {
         __atomic_store_n(&ctx->quarantined, true, __ATOMIC_RELEASE);
      } else {
         channel_destroy(ctx->channel);
         ctx->channel = NULL;
         if (ctx->timeline) {
            rm_semaphore_destroy(ctx->timeline);
            ctx->timeline = NULL;
         }
         ctx->sequence = 0;
      }
   }
   pthread_mutex_unlock(&ctx->lock);
   return rc;
}

bool nv_copy_context_quarantined(const nv_copy_context* ctx) {
   if (!ctx) {
      return false;
   }
   return __atomic_load_n(&ctx->quarantined, __ATOMIC_ACQUIRE);
}
