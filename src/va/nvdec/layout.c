#include "layout.h"

#include <drm_fourcc.h>
#include <errno.h>

#include "drm/layout.h"

static uint32_t decode_ceil_div(uint32_t value, uint32_t divisor) {
   return (uint32_t)(((uint64_t)value + divisor - 1) / divisor);
}

static bool decode_two_plane_layout(const nv_picture* pic, const nv_surface_alloc* dst, bool yuv_formats) {
   const nv_layout* layout = &dst->layout;
   const nv_plane *y = &layout->planes[0], *uv = &layout->planes[1];
   const nv_format* format = nv_format_find(layout->fourcc);
   bool fourcc_ok = yuv_formats ? format && nv_format_is_yuv_semiplanar(layout->fourcc) : layout->fourcc == DRM_FORMAT_NV12;
   bool is_444 = nv_format_is_444_semiplanar(layout->fourcc);
   if (!dst->placement.exportable || !fourcc_ok || layout->plane_count != 2 || layout->object_count != 1 || y->object_index || uv->object_index ||
       !pic->coded.width || !pic->coded.height || layout->allocation_size > UINT32_MAX || !nv_layout_covers(layout, pic->coded.width, pic->coded.height) ||
       !layout->width || !layout->height || y->offset || !y->pitch || (!is_444 && uv->pitch != y->pitch)) {
      return false;
   }
   const nv_plane_format* yf = &format->planes[0];
   const nv_plane_format* uvf = &format->planes[1];
   uint64_t y_row_bytes = (uint64_t)decode_ceil_div(layout->width, yf->x_divisor) * yf->channels * yf->bytes_per_channel;
   uint64_t uv_row_bytes = (uint64_t)decode_ceil_div(layout->width, uvf->x_divisor) * uvf->channels * uvf->bytes_per_channel;
   if (y->pitch < y_row_bytes || uv->pitch < uv_row_bytes || y->padded_rows < layout->height ||
       uv->padded_rows < decode_ceil_div(layout->height, uvf->y_divisor)) {
      return false;
   }
   uint64_t y_extent = (uint64_t)y->pitch * y->padded_rows;
   uint64_t uv_extent = (uint64_t)uv->pitch * uv->padded_rows;
   if (!y_extent || !uv_extent || y_extent > layout->image_size || uv->offset > layout->image_size || uv_extent > layout->image_size - uv->offset ||
       uv->offset < y_extent || layout->image_size > layout->allocation_size) {
      return false;
   }
   return true;
}

/* Two-plane semiplanar backends use one pitch for 4:2:0 and 4:2:2; 4:4:4
 * chroma is interleaved at full width and has its own pitch. Validate the
 * candidate before deriving private offsets or allocating memory. */
bool nv_decode_nv12_layout(const nv_picture* pic, const nv_surface_alloc* dst) {
   return decode_two_plane_layout(pic, dst, false);
}

bool nv_decode_yuv_layout(const nv_picture* pic, const nv_surface_alloc* dst) {
   return decode_two_plane_layout(pic, dst, true);
}

uint64_t nv_decode_modifier(const nv_decoder* dec, uint8_t gob_height) {
   if (!dec || !dec->have_drm_info || !gob_height) {
      return DRM_FORMAT_MOD_INVALID;
   }
   return DRM_FORMAT_MOD_NVIDIA_BLOCK_LINEAR_2D(0, dec->drm_info.sector_layout, dec->drm_info.page_kind_generation,
                                                dec->drm_info.generic_page_kind, gob_height);
}

bool nv_decode_local_modifier_matches(const nv_decoder* dec, const nv_layout* layout) {
   if (!dec || !dec->have_drm_info || layout->image_kind != NV_IMAGE_BLOCK_LINEAR || layout->modifier == DRM_FORMAT_MOD_INVALID) {
      return true;
   }
   uint8_t h = 0;
   if (!nv_nvidia_block_modifier_h(layout->modifier, &h)) {
      return false;
   }
   return layout->modifier == nv_decode_modifier(dec, h);
}

int nv_decode_private_layout(const nv_decoder* dec, uint32_t width, uint32_t height, uint32_t fourcc, nv_surface_alloc* out) {
   if (!out || !width || !height) {
      return -EINVAL;
   }
   uint32_t build_height = height;
   if (nv_format_is_444_semiplanar(fourcc)) {
      /* Match the native tiled presentation row padding so planar and
       * semiplanar 4:4:4 surfaces can share reference geometry. */
      if (height > UINT32_MAX - 63u) {
         return -EOVERFLOW;
      }
      build_height = (height + 63u) & ~63u;
   }
   nv_layout_params params = {
       .pitch_alignment = 64,
       .row_alignment = 32,
       .plane_alignment = 256,
       .allocation_alignment = 65536,
   };
   nv_surface_alloc req = {
       .placement = {
           .kind = RM_MEMORY_KIND_LOCAL,
           .alignment = 65536,
           .memory_flags = RM_MEMORY_IMAGE | RM_MEMORY_PERSISTENT | RM_MEMORY_CONTIGUOUS | RM_MEMORY_IGNORE_BANK | RM_MEMORY_BLOCK_LINEAR,
       },
   };
   int rc = nv_layout_build(&params, width, build_height, fourcc, &req.layout);
   if (rc) {
      return rc;
   }
   req.layout.height = height;
   req.layout.image_kind = NV_IMAGE_BLOCK_LINEAR;
   req.layout.gob_height = 1;
   req.layout.modifier = nv_decode_modifier(dec, 1);
   *out = req;
   return 0;
}

int nv_decode_private_layout_from(const nv_decoder* dec, const nv_layout* dst, uint32_t fourcc, nv_surface_alloc* out) {
   uint32_t build_height = dst->planes[0].padded_rows ? dst->planes[0].padded_rows : dst->height;
   int rc = nv_decode_private_layout(dec, dst->width, build_height, fourcc, out);
   if (!rc) {
      out->layout.height = dst->height;
   }
   return rc;
}

nv_surface_alloc nv_decode_private_image(const nv_decoder* dec, const nv_layout* layout, enum nv_image_kind kind) {
   nv_surface_alloc req = {
       .layout = *layout,
       .placement = {
           .kind = RM_MEMORY_KIND_LOCAL,
           .alignment = 65536,
           .memory_flags = RM_MEMORY_IMAGE | RM_MEMORY_PERSISTENT | RM_MEMORY_CONTIGUOUS | RM_MEMORY_IGNORE_BANK,
       },
   };
   req.layout.image_kind = kind;
   if (kind == NV_IMAGE_BLOCK_LINEAR) {
      /* NVDEC private reconstruction always writes two-GOB blocks, even when
       * the destination presentation layout is pitch-linear. */
      req.layout.gob_height = 1;
      req.placement.memory_flags |= RM_MEMORY_BLOCK_LINEAR;
      req.layout.modifier = nv_decode_modifier(dec, 1);
   } else {
      req.layout.gob_height = 0;
      req.layout.modifier = DRM_FORMAT_MOD_INVALID;
   }
   return req;
}

/* The NV12 packets program one set of pitches and field offsets for
 * the reconstruction and every prediction slot. Private reconstructions
 * carry DRM_FORMAT_MOD_INVALID because they are never exported; they still
 * use the same two-GOB block layout as an equivalent native presentation
 * allocation. */
bool nv_decode_matching_reference(const nv_decoder* dec, const nv_picture* pic, unsigned index, const nv_surface_alloc* target,
                                  const nv_surface_alloc* ref) {
   (void)dec;
   if (!pic || !target || !ref || index >= NV_MAX_REFERENCES || !pic->refs[index] ||
       pic->refs[index]->coded_width != pic->coded.width || pic->refs[index]->coded_height != pic->coded.height ||
       !nv_layout_covers(&ref->layout, pic->refs[index]->coded_width, pic->refs[index]->coded_height)) {
      return false;
   }
   bool modifiers_match = ref->layout.modifier == target->layout.modifier || ref->layout.modifier == DRM_FORMAT_MOD_INVALID ||
                          target->layout.modifier == DRM_FORMAT_MOD_INVALID;
   return ref->placement.kind == target->placement.kind && ref->layout.image_kind == target->layout.image_kind && ref->layout.gob_height == target->layout.gob_height &&
          modifiers_match && nv_layout_same_geometry(&ref->layout, &target->layout);
}
