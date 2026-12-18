#ifndef COMPAT_AV1_GRAIN_H
#define COMPAT_AV1_GRAIN_H

#include "av1_stream.h"
#include <classes/video/nvdec_drv.h>

void av1_prepare_grain(const GstAV1FilmGrainParams *grain, unsigned depth,
                       av1_fgs_cfg_t *config, AV1FilmGrainMemory *memory);

#endif
