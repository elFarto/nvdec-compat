#include "layout.h"

#include <drm_fourcc.h>
#include <errno.h>
#include <stdbool.h>

#define NV_PLANE(ch, bpc, xd, yd) \
    { .channels = (ch), .bytes_per_channel = (bpc), \
      .x_divisor = (xd), .y_divisor = (yd) }

static const nv_format formats[] = {
    {
        .fourcc = DRM_FORMAT_NV12, .bit_depth = 8, .container_bits = 8, .plane_count = 2,
        .planes = { NV_PLANE(1, 1, 1, 1), NV_PLANE(2, 1, 2, 2) },
    },
    {
        .fourcc = DRM_FORMAT_NV21, .bit_depth = 8, .container_bits = 8, .plane_count = 2,
        .planes = { NV_PLANE(1, 1, 1, 1), NV_PLANE(2, 1, 2, 2) },
    },
    {
        .fourcc = DRM_FORMAT_NV16, .bit_depth = 8, .container_bits = 8, .plane_count = 2,
        .planes = { NV_PLANE(1, 1, 1, 1), NV_PLANE(2, 1, 2, 1) },
    },
    {
        .fourcc = DRM_FORMAT_NV61, .bit_depth = 8, .container_bits = 8, .plane_count = 2,
        .planes = { NV_PLANE(1, 1, 1, 1), NV_PLANE(2, 1, 2, 1) },
    },
    {
        .fourcc = DRM_FORMAT_P010, .bit_depth = 10, .container_bits = 16, .plane_count = 2,
        .planes = { NV_PLANE(1, 2, 1, 1), NV_PLANE(2, 2, 2, 2) },
    },
    {
        .fourcc = DRM_FORMAT_P012, .bit_depth = 12, .container_bits = 16, .plane_count = 2,
        .planes = { NV_PLANE(1, 2, 1, 1), NV_PLANE(2, 2, 2, 2) },
    },
    {
        .fourcc = DRM_FORMAT_P016, .bit_depth = 16, .container_bits = 16, .plane_count = 2,
        .planes = { NV_PLANE(1, 2, 1, 1), NV_PLANE(2, 2, 2, 2) },
    },
    {
        .fourcc = DRM_FORMAT_P210, .bit_depth = 10, .container_bits = 16, .plane_count = 2,
        .planes = { NV_PLANE(1, 2, 1, 1), NV_PLANE(2, 2, 2, 1) },
    },
    {
        .fourcc = DRM_FORMAT_YUV420, .bit_depth = 8, .container_bits = 8, .plane_count = 3,
        .planes = { NV_PLANE(1, 1, 1, 1), NV_PLANE(1, 1, 2, 2), NV_PLANE(1, 1, 2, 2) },
    },
    {
        .fourcc = DRM_FORMAT_YUV444, .bit_depth = 8, .container_bits = 8, .plane_count = 3,
        .planes = { NV_PLANE(1, 1, 1, 1), NV_PLANE(1, 1, 1, 1), NV_PLANE(1, 1, 1, 1) },
    },
};

const nv_format *nv_format_find(uint32_t fourcc)
{
    for (size_t i = 0; i < sizeof formats / sizeof *formats; ++i) {
        if (formats[i].fourcc == fourcc) {
            return &formats[i];
        }
    }
    return NULL;
}

const nv_format *nv_format_table(size_t *count)
{
    if (count) {
        *count = sizeof formats / sizeof *formats;
    }
    return formats;
}

bool nv_layout_valid(const nv_layout *layout)
{
    return layout && layout->width && layout->height &&
           layout->object_count == 1 &&
           layout->plane_count && layout->plane_count <= 4 &&
           layout->image_size && layout->image_size <= layout->allocation_size;
}

/* Compare plane geometry independently of tiling for detile copies. */
bool nv_layout_same_geometry(const nv_layout *a, const nv_layout *b)
{
    if (a->fourcc != b->fourcc ||
        a->object_count != b->object_count || a->plane_count != b->plane_count ||
        a->image_size != b->image_size || a->allocation_size != b->allocation_size) {
        return false;
    }
    for (uint32_t i = 0; i < a->plane_count; ++i) {
        const nv_plane *x = &a->planes[i], *y = &b->planes[i];
        if (x->object_index != y->object_index || x->pitch != y->pitch ||
            x->offset != y->offset || x->padded_rows != y->padded_rows) {
            return false;
        }
    }
    return true;
}
