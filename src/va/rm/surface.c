#include "surface.h"

#include <errno.h>
#include <stdlib.h>

#include "transport.h"

static void unmap_cpu_surface(nv_surface *surface)
{
    for (uint32_t i = 0; i < 4; ++i) {
        if (surface->cpu_maps[i].base) {
            rm_memory_cpu_unmap(surface->objects[i].memory,
                                &surface->cpu_maps[i]);
            surface->cpu_maps[i] = (rm_cpu_mapping){0};
        }
    }
}

static void release_surface_storage(nv_surface *surface)
{
    unmap_cpu_surface(surface);
    for (uint32_t i = 0; i < 4; ++i) {
        if (surface->object_maps[i].va) {
            rm_memory_gpu_unmap(surface->dev, &surface->object_maps[i]);
        }
    }
    rm_tlb_invalidate_if_pending(surface->dev);

    for (uint32_t i = 0; i < surface->layout.object_count && i < 4; ++i) {
        if (surface->objects[i].memory) {
            rm_memory_unref(surface->objects[i].memory);
            surface->objects[i].memory = NULL;
        }
    }
    free(surface);
}

int surface_create(rm_device *dev, const nv_surface_desc *desc,
                   nv_surface **out)
{
    if (!dev || !desc || !out || !desc->usage) {
        return -EINVAL;
    }
    nv_layout layout = {0};
    int rc = nv_layout_select(&dev->profile.layout, desc->width,
                              desc->height, desc->fourcc, desc->usage,
                              &layout);
    if (rc) {
        return rc;
    }

    nv_surface *surface = calloc(1, sizeof *surface);
    if (!surface) {
        return -ENOMEM;
    }
    surface->dev = dev;
    surface->layout = layout;
    surface->generation = 1;
    surface->refs = 1;

    const nv_layout_caps *caps = &dev->profile.layout;
    uint32_t image_flags = RM_MEMORY_IMAGE | RM_MEMORY_WRITE_COMBINE;
    if (desc->cpu_map) {
        image_flags |= RM_MEMORY_MAP_REQUIRED;
    }

    rc = rm_memory_alloc(dev, RM_MEMORY_LOCAL, layout.allocation_size,
                         caps->allocation_alignment, image_flags,
                         &surface->objects[0].memory);
    if (rc) {
        goto err;
    }
    surface->objects[0].offset = 0;
    surface->objects[0].size = layout.image_size;

    rm_region image_map = {
        .memory = surface->objects[0].memory,
        .offset = 0,
        .size = layout.allocation_size,
    };
    rc = rm_memory_gpu_map(dev, image_map,
                           RM_GPU_MAP_4KB | RM_GPU_MAP_DEFER_TLB,
                           &surface->object_maps[0]);
    if (rc) {
        goto err;
    }

    if (desc->cpu_map) {
        rc = rm_memory_cpu_map(surface->objects[0].memory, 0,
                               layout.allocation_size,
                               &surface->cpu_maps[0]);
        if (rc) {
            goto err;
        }
    }

    nv_surface_address *address = &surface->address;
    address->layout = layout;
    address->object_count = layout.object_count;
    address->plane_count = layout.plane_count;
    for (uint32_t i = 0; i < layout.object_count && i < 4; ++i) {
        address->object_va[i] = surface->object_maps[i].va;
    }
    for (uint32_t i = 0; i < layout.plane_count && i < 4; ++i) {
        const nv_plane *plane = &layout.planes[i];
        address->planes[i] = (nv_surface_plane){
            .object_index = plane->object_index,
            .pitch = plane->pitch,
            .padded_rows = plane->padded_rows,
            .offset = plane->offset,
            .gpu_va = address->object_va[plane->object_index] + plane->offset,
        };
    }
    *out = surface;
    return 0;

err:
    release_surface_storage(surface);
    return rc;
}

void surface_ref(nv_surface *surface)
{
    if (!surface || !surface->dev) {
        return;
    }
    pthread_mutex_lock(&surface->dev->rm_lock);
    ++surface->refs;
    pthread_mutex_unlock(&surface->dev->rm_lock);
}

void surface_unref(nv_surface *surface)
{
    if (!surface || !surface->dev) {
        return;
    }
    rm_device *dev = surface->dev;
    pthread_mutex_lock(&dev->rm_lock);
    bool last = --surface->refs == 0;
    pthread_mutex_unlock(&dev->rm_lock);
    if (!last) {
        return;
    }
    release_surface_storage(surface);
}

void surface_destroy(nv_surface *surface)
{
    surface_unref(surface);
}
