#ifndef NV_MPEG2_NVDEC_H
#define NV_MPEG2_NVDEC_H

#include "decoder.h"
#include "mpeg2.h"

int nv_mpeg2_nvdec_open(nv_decoder *dec, rm_device *dev);
int nv_mpeg2_nvdec_decode(nv_decoder *dec, const nv_picture_mpeg2 *pic,
                          const nv_layout *layout);

#endif
