#ifndef NV_VIDEO_PRESENTATION_H
#define NV_VIDEO_PRESENTATION_H

#include "drm/device.h"
#include "video/surface.h"

typedef enum nv_presentation_mode {
    NV_PRESENTATION_SAME_GPU,
    NV_PRESENTATION_OTHER_NVIDIA,
    NV_PRESENTATION_FOREIGN,
} nv_presentation_mode;

enum nv_presentation_use {
    NV_PRESENT_EXPORT,
    NV_PRESENT_EXPORT_WRITE,
    NV_PRESENT_DIRECT,
    NV_PRESENT_DETACHED,
};

/* Fixed at display creation. The consumer can differ from the RM device. */
typedef struct nv_presentation_policy {
    nv_presentation_mode mode;
    nv_layout_caps layout;
    enum nv_presentation_use nv12_path;
    uint64_t nv12_modifier;
} nv_presentation_policy;

void nv_presentation_init(nv_presentation_policy *policy, const rm_device *dev,
                          nv_presentation_mode mode, const nv_drm_device_info *consumer);
int nv_presentation_default(const nv_presentation_policy *policy, const nv_surface *surface,
                            nv_surface_alloc *out);
uint32_t nv_presentation_nv12_chroma(const nv_presentation_policy *policy,
                                    const nv_layout *layout);

/* Caller holds surface->lock. Export returns a new fd owned by the caller. */
int nv_presentation_ensure_locked(const nv_presentation_policy *policy,
                                  nv_surface *surface, enum nv_presentation_use use);
int nv_presentation_export_locked(nv_surface *surface, int drm_fd, int *fd);

#endif
