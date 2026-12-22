#ifndef NV_VA_MPEG4_PACKET_H
#define NV_VA_MPEG4_PACKET_H

#include <va/va.h>
#include "video/mpeg4.h"

VAStatus nv_va_mpeg4_repack(nv_picture_mpeg4 *pic, unsigned header_bits,
                            unsigned quant, bool reversible, bool h263);

#endif
