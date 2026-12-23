#include "layout.h"

#include <drm_fourcc.h>

static bool decode_two_plane_layout(const nv_picture* pic, const nv_surface_alloc* dst, bool high_depth_formats) {
   const nv_layout* layout = &dst->layout;
   const nv_plane *y = &layout->planes[0], *uv = &layout->planes[1];
   bool fourcc_ok = layout->fourcc == DRM_FORMAT_NV12 || (high_depth_formats && (layout->fourcc == DRM_FORMAT_P010 || layout->fourcc == DRM_FORMAT_P012));
   if (!dst->exportable || !fourcc_ok || layout->plane_count != 2 || layout->object_count != 1 || y->object_index || uv->object_index ||
       !pic->coded.width || !pic->coded.height || layout->allocation_size > UINT32_MAX || !nv_layout_covers(layout, pic->coded.width, pic->coded.height) ||
       y->pitch < layout->width || (y->pitch & 63) || uv->pitch != y->pitch || y->padded_rows < layout->height ||
       uv->padded_rows < (layout->height + 1ull) / 2 || y->offset || uv->offset != (uint64_t)y->pitch * y->padded_rows || uv->offset > layout->image_size ||
       layout->image_size > layout->allocation_size) {
      return false;
   }
   return (uint64_t)uv->pitch * uv->padded_rows <= layout->image_size - uv->offset;
}

/* The NV12 backends currently use one pitch for a contiguous NV12 pair.
 * Validate the candidate before deriving private offsets or allocating memory. */
bool nv_decode_nv12_layout(const nv_picture* pic, const nv_surface_alloc* dst) {
   return decode_two_plane_layout(pic, dst, false);
}

bool nv_decode_420_layout(const nv_picture* pic, const nv_surface_alloc* dst) {
   return decode_two_plane_layout(pic, dst, true);
}

nv_surface_alloc nv_decode_private_image(const nv_layout* layout, enum nv_image_kind kind) {
   nv_surface_alloc req = {
       .kind = RM_MEMORY_KIND_LOCAL,
       .image_kind = kind,
       .layout = *layout,
       .alignment = 65536,
       .memory_flags = RM_MEMORY_IMAGE | RM_MEMORY_PERSISTENT | RM_MEMORY_CONTIGUOUS | RM_MEMORY_IGNORE_BANK,
   };
   req.layout.modifier = DRM_FORMAT_MOD_INVALID;
   if (kind == NV_IMAGE_BLOCK_LINEAR) {
      req.memory_flags |= RM_MEMORY_BLOCK_LINEAR;
   }
   return req;
}

/* The NV12 packets program one set of pitches and field offsets for
 * the reconstruction and every prediction slot. */
bool nv_decode_matching_reference(const nv_surface_alloc* target, const nv_surface_alloc* ref) {
   return ref->kind == target->kind && ref->image_kind == target->image_kind && ref->layout.modifier == target->layout.modifier &&
          nv_layout_same_geometry(&ref->layout, &target->layout);
}
