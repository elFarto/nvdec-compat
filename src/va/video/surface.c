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
    if (storage->cpu.base) {
        rm_memory_cpu_unmap(storage->objects[0].memory, &storage->cpu);
    }
    unsigned count = storage->spec.split_planes ? 2 : 1;
    rm_device *dev = NULL;
    for (unsigned i = 0; i < count; ++i) {
        nv_surface_object *obj = &storage->objects[i];
        if (obj->prime_fd >= 0) {
            close(obj->prime_fd);
        }
        if (obj->gpu.va) {
            dev = obj->memory->dev;
            rm_memory_gpu_unmap(dev, &obj->gpu);
        }
    }
    if (dev) {
        rm_tlb_invalidate_if_pending(dev);
    }
    rm_va_range_free(&storage->range);
    for (unsigned i = 0; i < count; ++i) {
        rm_memory_unref(storage->objects[i].memory);
    }
    free(storage);
}

static int allocate_object(rm_device *dev, nv_surface_storage *storage, unsigned index,
                           uint64_t offset, uint64_t size)
{
    const nv_surface_alloc *req = &storage->spec;
    nv_surface_object *obj = &storage->objects[index];
    uint64_t alignment = req->alignment ? req->alignment :
                          dev->profile.layout.allocation_alignment;
    uint32_t flags = req->memory_flags;
    if (req->cpu_map) {
        flags |= RM_MEMORY_MAP_REQUIRED;
    }

    /* Vulkan imports each whole object. Map only the requested span so
     * padding at the end of Y never changes the decoder's UV offset. */
    uint64_t bytes = req->split_planes ? (size + 0xffffu) & ~0xffffull : size;
    int rc = rm_memory_alloc(dev, req->kind, bytes, alignment, flags, &obj->memory);
    if (rc) {
        return rc;
    }
    rm_region region = { .memory = obj->memory, .size = size };
    uint32_t map_flags = RM_GPU_MAP_4KB | RM_GPU_MAP_DEFER_TLB;
    if (req->kind != RM_MEMORY_KIND_LOCAL) {
        map_flags |= RM_GPU_MAP_COHERENT;
    }
    return rm_memory_gpu_map_range(dev, req->split_planes ? &storage->range : NULL,
                                   offset, region, map_flags, &obj->gpu);
}

static int allocate_split(rm_device *dev, nv_surface_storage *storage)
{
    const nv_surface_alloc *req = &storage->spec;
    const nv_layout *layout = &req->layout;
    uint64_t uv = layout->planes[1].offset;
    if (!dev->profile.virtual_ranges || req->cpu_map || req->kind != RM_MEMORY_KIND_LOCAL ||
        layout->plane_count != 2 || layout->planes[0].offset || !uv || (uv & 0xfff) ||
        uv >= layout->image_size || layout->allocation_size > UINT32_MAX - 0xffffu) {
        return -ENOTSUP;
    }

    int rc = rm_va_range_alloc(dev, &storage->range, layout->allocation_size,
                               req->alignment, dev->client, true);
    if (!rc) {
        rc = allocate_object(dev, storage, 0, 0, uv);
    }
    if (!rc) {
        rc = allocate_object(dev, storage, 1, uv, layout->allocation_size - uv);
    }
    if (!rc && storage->objects[1].gpu.va != storage->objects[0].gpu.va + uv) {
        return -EINVAL;
    }
    return rc;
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
    for (unsigned i = 0; i < NV_SURFACE_MAX_OBJECTS; ++i) {
        storage->objects[i].prime_fd = -1;
    }
    int rc = req->split_planes ? allocate_split(dev, storage) :
             allocate_object(dev, storage, 0, 0, layout->allocation_size);
    if (!rc && req->cpu_map) {
        rc = rm_memory_cpu_map(storage->objects[0].memory, 0, layout->allocation_size,
                               &storage->cpu);
    }
    if (rc) {
        surface_storage_unref(storage);
        return rc;
    }
    *out = storage;
    return 0;
}

bool surface_spec_matches(const nv_surface_alloc *spec, const nv_surface_alloc *req)
{
    return spec->split_planes == req->split_planes &&
           spec->image_kind == req->image_kind && spec->kind == req->kind &&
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
        (desc->modifier_count && !desc->modifiers)) {
        return -EINVAL;
    }
    nv_layout layout = {0};
    int rc = nv_layout_select(&dev->profile.layout, desc->width,
                              desc->height, desc->fourcc,
                              desc->usage | NV_SURFACE_USAGE_EXPORT,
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
    surface_storage_unref(surface->display);
    surface_storage_unref(surface->presentation);
    free(surface->modifiers);
    pthread_mutex_destroy(&surface->lock);
    free(surface);
}
