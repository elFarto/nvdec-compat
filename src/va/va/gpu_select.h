#ifndef NV_VA_GPU_SELECT_H
#define NV_VA_GPU_SELECT_H

#include "drm/device.h"
#include "rm/device.h"

typedef enum nv_presentation_mode {
    NV_PRESENTATION_SAME_GPU,
    NV_PRESENTATION_OTHER_NVIDIA,
    NV_PRESENTATION_FOREIGN,
} nv_presentation_mode;

typedef struct nv_gpu_selection {
    const rm_card_info *card;
    nv_presentation_mode presentation;
    const char *source;
} nv_gpu_selection;

int nv_gpu_select(const rm_inventory *inventory,
                  const nv_drm_device_info *drm_info,
                  const char *nvd_gpu,
                  nv_gpu_selection *out);
const char *nv_presentation_mode_name(nv_presentation_mode mode);

#endif
