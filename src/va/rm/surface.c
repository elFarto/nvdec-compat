#include "surface.h"

#include <errno.h>
#include <stdlib.h>
#include <unistd.h>

static void release_storage(nv_surface_storage *storage)
{
    if (!storage) {
        return;
    }
    if (storage->prime_fd >= 0) {
        close(storage->prime_fd);
    }
    rm_device *dev = storage->region.memory ? storage->region.memory->dev :
                                                NULL;
    if (storage->cpu.base && storage->region.memory) {
        rm_memory_cpu_unmap(storage->region.memory, &storage->cpu);
    }
    if (storage->gpu.va && dev) {
        rm_memory_gpu_unmap(dev, &storage->gpu);
        rm_tlb_invalidate_if_pending(dev);
    }
    if (storage->owned && storage->region.memory) {
        rm_memory_unref(storage->region.memory);
    }
    *storage = (nv_surface_storage){0};
    free(storage);
}

static int alloc_storage(rm_device *dev, const nv_surface_alloc *req,
                         nv_surface_storage **out)
{
    nv_surface_storage *storage = calloc(1, sizeof *storage);
    if (!storage) {
        return -ENOMEM;
    }
    storage->prime_fd = -1;
    uint64_t alignment = req->alignment ? req->alignment :
                          dev->profile.layout.allocation_alignment;
    uint32_t memory_flags = req->memory_flags;
    if (req->cpu_map) {
        memory_flags |= RM_MEMORY_MAP_REQUIRED;
    }

    int rc = rm_memory_alloc(dev, req->kind, req->size, alignment,
                             memory_flags, &storage->region.memory);
    if (rc) {
        goto err;
    }
    storage->region.offset = 0;
    storage->region.size = req->size;
    storage->owned = true;

    rc = rm_memory_gpu_map(dev, storage->region,
                           RM_GPU_MAP_4KB | RM_GPU_MAP_DEFER_TLB |
                           (req->kind != RM_MEMORY_KIND_LOCAL ? RM_GPU_MAP_COHERENT : 0),
                           &storage->gpu);
    if (rc) {
        goto err;
    }
    if (req->cpu_map) {
        rc = rm_memory_cpu_map(storage->region.memory, 0, req->size,
                               &storage->cpu);
        if (rc) {
            goto err;
        }
    }
    storage->modifier = req->modifier;
    *out = storage;
    return 0;

err:
    release_storage(storage);
    return rc;
}

static int ensure_storage_locked(nv_surface *surface,
                                 nv_surface_storage **slot,
                                 const nv_surface_alloc *req,
                                 const rm_region **region,
                                 uint64_t *gpu_va, bool decode)
{
    nv_surface_storage *storage = *slot;
    if (storage) {
        if (req->size > storage->region.size) {
            return -ENOSPC;
        }
        if (req->modifier != storage->modifier ||
            req->kind != storage->region.memory->kind) {
            return -EINVAL;
        }
        if (decode && req->exportable && !surface->exportable) {
            return -ENOTSUP;
        }
        if (req->cpu_map && !storage->cpu.base) {
            int rc = rm_memory_cpu_map(storage->region.memory, 0,
                                       storage->region.size, &storage->cpu);
            if (rc) {
                return rc;
            }
        }
        *region = &storage->region;
        *gpu_va = storage->gpu.va;
        return 0;
    }

    int rc = alloc_storage(surface->dev, req, &storage);
    if (rc) {
        return rc;
    }
    *slot = storage;
    if (decode) {
        surface->exportable = req->exportable;
    }
    *region = &storage->region;
    *gpu_va = storage->gpu.va;
    return 0;
}

int surface_create(rm_device *dev, const nv_surface_desc *desc,
                   nv_surface **out)
{
    if (!dev || !desc || !out || !desc->width || !desc->height ||
        !desc->usage) {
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
    surface->modifier = desc->modifier;
    surface->modifier_requested = desc->modifier_requested;
    surface->generation = 1;
    surface->refs = 1;
    *out = surface;
    return 0;
}

int surface_ensure_decode(nv_surface *surface,
                          const nv_surface_alloc *req,
                          const rm_region **region,
                          uint64_t *gpu_va)
{
    if (!surface || !surface->dev || !req || !req->size || !region ||
        !gpu_va) {
        return -EINVAL;
    }
    pthread_mutex_lock(&surface->lock);
    if (req->exportable && surface->modifier_requested &&
        surface->modifier != req->modifier) {
        pthread_mutex_unlock(&surface->lock);
        return -ENOTSUP;
    }
    int rc = ensure_storage_locked(surface, &surface->decode, req, region,
                                   gpu_va, true);
    pthread_mutex_unlock(&surface->lock);
    return rc;
}

int surface_ensure_presentation(nv_surface *surface,
                                const nv_surface_alloc *req,
                                const rm_region **region,
                                uint64_t *gpu_va)
{
    if (!surface || !surface->dev || !req || !req->size || !region ||
        !gpu_va) {
        return -EINVAL;
    }
    pthread_mutex_lock(&surface->lock);
    if (surface->modifier_requested && surface->modifier != req->modifier) {
        pthread_mutex_unlock(&surface->lock);
        return -ENOTSUP;
    }
    int rc = ensure_storage_locked(surface, &surface->presentation, req,
                                   region, gpu_va, false);
    pthread_mutex_unlock(&surface->lock);
    return rc;
}

static void release_surface(nv_surface *surface)
{
    pthread_mutex_lock(&surface->lock);
    nv_surface_storage *decode = surface->decode;
    nv_surface_storage *presentation = surface->presentation;
    surface->decode = NULL;
    surface->presentation = NULL;
    pthread_mutex_unlock(&surface->lock);

    release_storage(decode);
    release_storage(presentation);
    pthread_mutex_destroy(&surface->lock);
    free(surface);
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
    release_surface(surface);
}

void surface_destroy(nv_surface *surface)
{
    surface_unref(surface);
}
