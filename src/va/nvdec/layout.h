#ifndef NV_DECODE_LAYOUT_H
#define NV_DECODE_LAYOUT_H

#include "video/decoder.h"

bool nv_decode_nv12_layout(const nv_picture* pic, const nv_surface_alloc* dst);
bool nv_decode_420_layout(const nv_picture* pic, const nv_surface_alloc* dst);
nv_surface_alloc nv_decode_private_image(const nv_layout* layout, enum nv_image_kind kind);
bool nv_decode_matching_reference(const nv_surface_alloc* target, const nv_surface_alloc* ref);

#endif
