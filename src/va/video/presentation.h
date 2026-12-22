#ifndef NV_VIDEO_PRESENTATION_H
#define NV_VIDEO_PRESENTATION_H

#include "drm/device.h"
#include "video/surface.h"
#include "video/layout_policy.h"

typedef enum nv_presentation_mode {
    NV_PRESENTATION_SAME_GPU,
    NV_PRESENTATION_OTHER_NVIDIA,
    NV_PRESENTATION_FOREIGN,
} nv_presentation_mode;

enum nv_presentation_layout {
    NV_PRESENT_GENERIC,
    NV_PRESENT_TILED_NV12,
    NV_PRESENT_LINEAR_NV12,
};

/* Fixed at display creation. The consumer can differ from the RM device. */
typedef struct nv_presentation_policy {
    nv_presentation_mode mode;
    nv_layout_policy layout;
    enum nv_presentation_layout nv12_path;
    uint64_t nv12_modifier;
    bool split_planes;
} nv_presentation_policy;

void nv_presentation_init(nv_presentation_policy *policy, const rm_device *dev,
                          const nv_layout_policy *layout,
                          nv_presentation_mode mode, const nv_drm_device_info *consumer,
                          bool split_planes);
int nv_presentation_default(const nv_presentation_policy *policy, const nv_surface *surface,
                            nv_surface_alloc *out);
void nv_presentation_surface_usage(const nv_presentation_policy *policy,
                                   nv_surface_desc *desc);
uint32_t nv_presentation_nv12_chroma(const nv_presentation_policy *policy,
                                    const nv_layout *layout);

typedef struct nv_export_object {
    int fd;
    uint32_t size;
} nv_export_object;

/* Caller holds surface->lock. On success the caller owns one fd per object.
 * Translate the planned layout to object-relative offsets in the caller's copy. */
int nv_presentation_export_locked(nv_surface_storage *storage, int drm_fd,
                                   nv_layout *layout, nv_export_object *objects);

#endif
