#include "surface.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

void surface_storage_ref(nv_surface_storage *storage)
{
    atomic_fetch_add_explicit(&storage->refs, 1, memory_order_relaxed);
}

void surface_storage_unref(nv_surface_storage *storage)
{
    if (!storage || atomic_fetch_sub_explicit(&storage->refs, 1, memory_order_acq_rel) != 1) {
        return;
    }
    if (storage->prime_fd >= 0) {
        close(storage->prime_fd);
    }
    rm_memory *memory = storage->region.memory;
    rm_device *dev = memory ? memory->dev : NULL;
    if (storage->cpu.base && memory) {
        rm_memory_cpu_unmap(memory, &storage->cpu);
    }
    if (storage->gpu.va && dev) {
        rm_memory_gpu_unmap(dev, &storage->gpu);
        rm_tlb_invalidate_if_pending(dev);
    }
    rm_memory_unref(memory);
    free(storage);
}

int surface_storage_alloc(rm_device *dev, const nv_surface_alloc *req,
                          nv_surface_storage **out)
{
    const nv_layout *layout = &req->layout;
    if (!layout->width || !layout->height || layout->object_count != 1 ||
        !layout->plane_count || layout->plane_count > 4 ||
        !layout->image_size || layout->image_size > layout->allocation_size) {
        return -EINVAL;
    }
    nv_surface_storage *storage = calloc(1, sizeof *storage);
    if (!storage) {
        return -ENOMEM;
    }
    atomic_init(&storage->refs, 1);
    storage->spec = *req;
    storage->prime_fd = -1;
    uint64_t alignment = req->alignment ? req->alignment :
                          dev->profile.layout.allocation_alignment;
    uint32_t memory_flags = req->memory_flags;
    if (req->cpu_map) {
        memory_flags |= RM_MEMORY_MAP_REQUIRED;
    }

    int rc = rm_memory_alloc(dev, req->kind, req->layout.allocation_size, alignment,
                             memory_flags, &storage->region.memory);
    if (rc) {
        goto err;
    }
    storage->region.offset = 0;
    storage->region.size = req->layout.allocation_size;

    rc = rm_memory_gpu_map(dev, storage->region,
                           RM_GPU_MAP_4KB | RM_GPU_MAP_DEFER_TLB |
                           (req->kind != RM_MEMORY_KIND_LOCAL ? RM_GPU_MAP_COHERENT : 0),
                           &storage->gpu);
    if (rc) {
        goto err;
    }
    if (req->cpu_map) {
        rc = rm_memory_cpu_map(storage->region.memory, 0, req->layout.allocation_size,
                               &storage->cpu);
        if (rc) {
            goto err;
        }
    }
    *out = storage;
    return 0;

err:
    surface_storage_unref(storage);
    return rc;
}

bool surface_spec_matches(const nv_surface_alloc *spec, const nv_surface_alloc *req)
{
    return spec->image_kind == req->image_kind && spec->kind == req->kind &&
           spec->alignment == req->alignment &&
           spec->memory_flags == req->memory_flags &&
           spec->exportable == req->exportable && (!req->cpu_map || spec->cpu_map) &&
           spec->layout.modifier == req->layout.modifier &&
           nv_layout_covers(&spec->layout, req->layout.width, req->layout.height) &&
           nv_layout_same_geometry(&spec->layout, &req->layout);
}

bool surface_allows_modifier(const nv_surface *surface, uint64_t modifier)
{
    for (uint32_t i = 0; i < surface->modifier_count; ++i) {
        if (surface->modifiers[i] == modifier) {
            return true;
        }
    }
    return !surface->modifier_count;
}

int surface_create(rm_device *dev, const nv_surface_desc *desc,
                   nv_surface **out)
{
    if (!dev || !desc || !out || !desc->width || !desc->height ||
        !desc->usage || (desc->modifier_count && !desc->modifiers)) {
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
    if (pthread_mutex_init(&surface->lock, NULL) != 0) {
        free(surface);
        return -ENOMEM;
    }
    surface->dev = dev;
    surface->width = desc->width;
    surface->height = desc->height;
    surface->fourcc = desc->fourcc;
    surface->usage = desc->usage;
    if (desc->modifier_count) {
        surface->modifiers = calloc(desc->modifier_count, sizeof *surface->modifiers);
        if (!surface->modifiers) {
            pthread_mutex_destroy(&surface->lock);
            free(surface);
            return -ENOMEM;
        }
        surface->modifier_count = desc->modifier_count;
        memcpy(surface->modifiers, desc->modifiers, desc->modifier_count * sizeof *surface->modifiers);
    }
    surface->generation = 1;
    atomic_init(&surface->refs, 1);
    *out = surface;
    return 0;
}

void surface_ref(nv_surface *surface)
{
    if (surface) {
        atomic_fetch_add_explicit(&surface->refs, 1, memory_order_relaxed);
    }
}

void surface_unref(nv_surface *surface)
{
    if (!surface || atomic_fetch_sub_explicit(&surface->refs, 1, memory_order_acq_rel) != 1) {
        return;
    }
    surface_storage_unref(surface->decode);
    surface_storage_unref(surface->presentation);
    free(surface->modifiers);
    pthread_mutex_destroy(&surface->lock);
    free(surface);
}
