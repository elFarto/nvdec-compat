#ifndef NV_MPEG2_KEPLER_H
#define NV_MPEG2_KEPLER_H

#include "decoder.h"
#include "mpeg2.h"

/* Fixed VP5 intermediate ring and scratch sizes from the GK104 traces. */
enum { KEPLER_MPEG2_MAX_WIDTH = 640, KEPLER_MPEG2_MAX_HEIGHT = 368 };

int nv_mpeg2_kepler_open(nv_decoder *dec, rm_device *dev);
int nv_mpeg2_kepler_decode(nv_decoder *dec, const nv_picture_mpeg2 *pic,
                          const nv_layout *layout);

#endif
