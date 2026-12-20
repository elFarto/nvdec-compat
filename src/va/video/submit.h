#ifndef NV_VIDEO_SUBMIT_H
#define NV_VIDEO_SUBMIT_H

#include "video/plan.h"

/* Target and references stay locked through submission and completion. */
int nv_prepare_picture_locked(const nv_presentation_policy *policy, const nv_decoder *dec,
                              const nv_picture *pic, nv_bindings *bindings,
                              nv_surface_update *update);

#endif
