#ifndef NV_VA_BITSTREAM_H
#define NV_VA_BITSTREAM_H

#include <va/va.h>

#include "nvdec/picture.h"

VAStatus nv_va_bitstream_slice(nv_bitstream *stream, const uint8_t *data,
                                size_t size, uint32_t flag);
VAStatus nv_va_bitstream_finish(nv_bitstream *stream, const uint8_t *trailer,
                                 size_t size);

#endif
