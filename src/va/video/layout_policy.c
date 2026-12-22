#include "layout_policy.h"

#include <errno.h>
#include <string.h>

#include <drm_fourcc.h>

#include "rm/profile.h"

static const uint32_t formats_kepler[] = {
    DRM_FORMAT_NV12,
};

static const uint32_t formats_pascal[] = {
    DRM_FORMAT_NV12,
};

static const uint32_t formats_modern[] = {
    DRM_FORMAT_NV12, DRM_FORMAT_NV21, DRM_FORMAT_NV16, DRM_FORMAT_NV61,
    DRM_FORMAT_P010, DRM_FORMAT_P012, DRM_FORMAT_P016, DRM_FORMAT_P210,
    DRM_FORMAT_YUV420, DRM_FORMAT_YUV444,
};

static void set_formats(nv_layout_policy *layout, const uint32_t *formats,
                        size_t count)
{
    memset(layout->supported_fourccs, 0, sizeof layout->supported_fourccs);
    layout->fourcc_count = 0;
    for (size_t i = 0; i < count && i < 16; ++i) {
        layout->supported_fourccs[layout->fourcc_count++] = formats[i];
    }
}

void nv_layout_policy_init(nv_layout_policy *out, const rm_profile *profile)
{
    if (!out) {
        return;
    }
    *out = (nv_layout_policy){
        .pitch_alignment = 256,
        .row_alignment = 1,
        .plane_alignment = 256,
        .allocation_alignment = NV_LAYOUT_DEFAULT_ALLOCATION_ALIGNMENT,
        .max_width = 8192,
        .max_height = 8192,
    };
    if (!profile) {
        return;
    }
    switch (profile->kind) {
    case RM_PROFILE_KEPLER:
        set_formats(out, formats_kepler,
                    sizeof formats_kepler / sizeof *formats_kepler);
        out->max_width = 4096;
        out->max_height = 4096;
        break;
    case RM_PROFILE_PASCAL:
        set_formats(out, formats_pascal,
                    sizeof formats_pascal / sizeof *formats_pascal);
        break;
    case RM_PROFILE_AMPERE:
    case RM_PROFILE_HOPPER:
    case RM_PROFILE_BLACKWELL:
        set_formats(out, formats_modern,
                    sizeof formats_modern / sizeof *formats_modern);
        break;
    default:
        break;
    }
}

bool nv_layout_supports_fourcc(const nv_layout_policy *layout,
                               uint32_t fourcc)
{
    if (!layout) {
        return false;
    }
    for (uint32_t i = 0; i < layout->fourcc_count && i < 16; ++i) {
        if (layout->supported_fourccs[i] == fourcc) {
            return true;
        }
    }
    return false;
}

int nv_layout_validate_surface(const nv_layout_policy *layout,
                               uint32_t width, uint32_t height,
                               uint32_t fourcc, uint32_t usage)
{
    if (!layout || !width || !height || !usage) {
        return -EINVAL;
    }
    if ((layout->max_width && width > layout->max_width) ||
        (layout->max_height && height > layout->max_height)) {
        return -ERANGE;
    }
    if (!nv_layout_supports_fourcc(layout, fourcc) ||
        !nv_format_find(fourcc)) {
        return -ENOTSUP;
    }
    return 0;
}

static bool add_overflow(uint64_t a, uint64_t b, uint64_t *out)
{
    if (a > UINT64_MAX - b) {
        return true;
    }
    *out = a + b;
    return false;
}

static bool mul_overflow(uint64_t a, uint64_t b, uint64_t *out)
{
    if (a && b > UINT64_MAX / a) {
        return true;
    }
    *out = a * b;
    return false;
}

static bool align_up(uint64_t value, uint64_t alignment, uint64_t *out)
{
    if (!alignment) {
        alignment = 1;
    }
    uint64_t remainder = value % alignment;
    if (!remainder) {
        *out = value;
        return false;
    }
    return add_overflow(value, alignment - remainder, out);
}

static uint32_t ceil_div(uint32_t value, uint32_t divisor)
{
    if (!divisor) {
        return value;
    }
    return (uint32_t)(((uint64_t)value + divisor - 1) / divisor);
}

int nv_layout_select(const nv_layout_policy *caps, uint32_t width,
                     uint32_t height, uint32_t fourcc, uint32_t usage,
                     nv_layout *out)
{
    if (!out) {
        return -EINVAL;
    }
    int rc = nv_layout_validate_surface(caps, width, height, fourcc, usage);
    if (rc) {
        return rc;
    }
    const nv_format *format = nv_format_find(fourcc);
    if (!format) {
        return -ENOTSUP;
    }

    nv_layout layout = {0};
    layout.width = width;
    layout.height = height;
    layout.fourcc = fourcc;
    layout.plane_count = format->plane_count;
    layout.object_count = 1;

    uint64_t pitch_align = caps->pitch_alignment ? caps->pitch_alignment : 1;
    uint64_t row_align = caps->row_alignment ? caps->row_alignment : 1;
    uint64_t plane_align = caps->plane_alignment ? caps->plane_alignment : 1;

    uint64_t offset = 0;
    uint64_t image_end = 0;
    for (uint32_t i = 0; i < format->plane_count; ++i) {
        const nv_plane_format *pf = &format->planes[i];
        uint64_t tw = ceil_div(width, pf->x_divisor);
        uint64_t th = ceil_div(height, pf->y_divisor);
        uint64_t row_bytes;
        if (mul_overflow(tw, pf->channels, &row_bytes) ||
            mul_overflow(row_bytes, pf->bytes_per_channel, &row_bytes)) {
            return -EOVERFLOW;
        }
        uint64_t pitch;
        if (align_up(row_bytes, pitch_align, &pitch) || pitch > UINT32_MAX) {
            return -EOVERFLOW;
        }
        uint64_t rows;
        if (align_up(th, row_align, &rows) || rows > UINT32_MAX) {
            return -EOVERFLOW;
        }
        uint64_t plane_offset;
        if (align_up(offset, plane_align, &plane_offset)) {
            return -EOVERFLOW;
        }
        uint64_t plane_size, plane_end;
        if (mul_overflow(pitch, rows, &plane_size) ||
            add_overflow(plane_offset, plane_size, &plane_end)) {
            return -EOVERFLOW;
        }
        layout.planes[i].object_index = 0;
        layout.planes[i].pitch = (uint32_t)pitch;
        layout.planes[i].padded_rows = (uint32_t)rows;
        layout.planes[i].offset = plane_offset;
        offset = plane_end;
        if (plane_end > image_end) {
            image_end = plane_end;
        }
    }
    layout.image_size = image_end;

    uint64_t allocation_align = caps->allocation_alignment ?
                                caps->allocation_alignment : 1;
    if (align_up(image_end, allocation_align, &layout.allocation_size)) {
        return -EOVERFLOW;
    }
    *out = layout;
    return 0;
}
