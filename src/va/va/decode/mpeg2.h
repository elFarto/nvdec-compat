#ifndef NV_VA_DECODE_MPEG2_H
#define NV_VA_DECODE_MPEG2_H

#include "context.h"

extern const nv_va_codec_ops nv_va_mpeg2_ops;

VAStatus nv_va_mpeg2_submit(nv_va_context *ctx, const nv_picture *picture);

VAStatus nv_va_mpeg2_surface_attributes(nv_driver *drv, VASurfaceAttrib *attrs,
                                        unsigned *count);

#endif
