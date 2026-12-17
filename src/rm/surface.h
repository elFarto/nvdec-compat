#ifndef NV_RM_SURFACE_H
#define NV_RM_SURFACE_H

#include <stdbool.h>
#include <stdint.h>

#include "device.h"
#include "memory.h"
#include "../drm/layout.h"

typedef struct nv_surface_desc {
    uint32_t width;
    uint32_t height;
    uint32_t fourcc;
    uint32_t usage;          /* enum nv_surface_usage bitmask */
    bool cpu_map;
} nv_surface_desc;

typedef struct nv_surface_plane {
    uint32_t object_index;
    uint32_t pitch;
    uint32_t padded_rows;
    uint64_t offset;
    uint64_t gpu_va; /* object base VA + plane offset */
} nv_surface_plane;

typedef struct nv_surface_address {
    uint32_t object_count;
    uint32_t plane_count;
    uint64_t object_va[4];
    nv_surface_plane planes[4];
    nv_layout layout;
} nv_surface_address;

typedef struct nv_surface {
    rm_device *dev;
    nv_layout layout;
    uint64_t modifier; /* computed from memory type and decoder layout */
    rm_region objects[4];
    rm_region aux; /* decoder-attached auxiliary storage */
    rm_gpu_mapping object_maps[4];
    rm_cpu_mapping cpu_maps[4];
    nv_surface_address address;
    uint64_t generation;
    uint32_t refs;
} nv_surface;

int surface_create(rm_device *dev, const nv_surface_desc *desc,
                   nv_surface **out);
void surface_ref(nv_surface *surface);
void surface_unref(nv_surface *surface);
void surface_destroy(nv_surface *surface);

#endif
