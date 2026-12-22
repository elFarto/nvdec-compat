#ifndef NV_VIDEO_LAYOUT_POLICY_H
#define NV_VIDEO_LAYOUT_POLICY_H

#include <stdbool.h>
#include <stdint.h>

#include "drm/layout.h"

typedef struct rm_profile rm_profile;

/* Format and plane-layout capabilities owned by the video side. RM reports
 * hardware/protocol facts in rm_profile; this policy translates them into the
 * surface layouts and format set the VA driver accepts. */
typedef struct nv_layout_policy {
    uint32_t supported_fourccs[16];
    uint32_t fourcc_count;
    uint32_t pitch_alignment;
    uint32_t row_alignment;
    uint32_t plane_alignment;
    uint64_t allocation_alignment;
    uint64_t max_width;
    uint64_t max_height;
} nv_layout_policy;

enum { NV_LAYOUT_DEFAULT_ALLOCATION_ALIGNMENT = 0x100 };

void nv_layout_policy_init(nv_layout_policy *out, const rm_profile *profile);
bool nv_layout_supports_fourcc(const nv_layout_policy *layout, uint32_t fourcc);
int nv_layout_validate_surface(const nv_layout_policy *layout,
                               uint32_t width, uint32_t height,
                               uint32_t fourcc, uint32_t usage);
int nv_layout_select(const nv_layout_policy *caps, uint32_t width,
                     uint32_t height, uint32_t fourcc, uint32_t usage,
                     nv_layout *out);

#endif
