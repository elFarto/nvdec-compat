#include "export.h"

#include <errno.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <drm_fourcc.h>
#include <va/va_drmcommon.h>

#include "drm/dmabuf.h"
#include "drm/layout.h"
#include "export_desc.h"
#include "log.h"
#include "rm/memory.h"
#include "rm/surface.h"
#include "surface.h"

static int export_drm_fd(nv_driver *drv)
{
    pthread_mutex_lock(&drv->export_lock);
    int fd = drv->export_drm_fd;
    if (fd < 0) {
        int rc = nv_drm_open_render_node(&drv->rm->card.pci,
                                         drv->decode_gpu_id,
                                         drv->rm->driver.major,
                                         drv->rm->driver.minor, &fd);
        if (rc) {
            fd = rc;
        } else {
            drv->export_drm_fd = fd;
        }
    }
    pthread_mutex_unlock(&drv->export_lock);
    return fd;
}

static VAStatus ensure_presentation_layout(nv_driver *drv, nv_surface *surface,
                                           nv_layout *layout,
                                           const rm_region **region)
{
    if (nv_va_native_nv12(drv, surface)) {
        int rc = nv_va_ensure_nv12(drv, surface, layout, region);
        if (rc) {
            return VA_STATUS_ERROR_ALLOCATION_FAILED;
        }
        return VA_STATUS_SUCCESS;
    }

    int rc = nv_layout_select(&drv->rm->profile.layout, surface->width,
                              surface->height, surface->fourcc,
                              surface->usage | NV_SURFACE_USAGE_EXPORT,
                              layout);
    if (rc) {
        return VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT;
    }
    layout->allocation_size = (layout->allocation_size + 0xffffu) &
                              ~0xffffull;
    if (layout->allocation_size > UINT32_MAX) {
        return VA_STATUS_ERROR_ALLOCATION_FAILED;
    }

    pthread_mutex_lock(&surface->lock);
    if (surface->decode && surface->exportable &&
        surface->modifier == DRM_FORMAT_MOD_LINEAR &&
        surface->decode->region.size >= layout->allocation_size) {
        *region = &surface->decode->region;
        pthread_mutex_unlock(&surface->lock);
        return VA_STATUS_SUCCESS;
    }
    pthread_mutex_unlock(&surface->lock);

    nv_surface_alloc req = {
        .size = layout->allocation_size,
        .alignment = drv->rm->profile.layout.allocation_alignment,
        .memory_flags = RM_MEMORY_IMAGE | RM_MEMORY_PERSISTENT |
                        RM_MEMORY_CONTIGUOUS | RM_MEMORY_IGNORE_BANK,
        .modifier = DRM_FORMAT_MOD_LINEAR,
        .exportable = true,
        .cpu_map = false,
    };
    const rm_region *allocated = NULL;
    uint64_t gpu_va = 0;
    rc = surface_ensure_presentation(surface, &req, &allocated, &gpu_va);
    if (rc) {
        NV_LOG(NV_LOG_ERROR, "presentation allocation failed: %s",
               strerror(-rc));
        return VA_STATUS_ERROR_ALLOCATION_FAILED;
    }
    (void)gpu_va;
    *region = allocated;
    return VA_STATUS_SUCCESS;
}

static VAStatus build_export(nv_driver *drv, nv_surface *surface,
                             uint32_t mem_type, uint32_t flags,
                             void *descriptor)
{
    bool separate = (flags & VA_EXPORT_SURFACE_SEPARATE_LAYERS) != 0;
    bool composed = (flags & VA_EXPORT_SURFACE_COMPOSED_LAYERS) != 0;
    if (separate == composed) {
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }
    if (!nv_va_native_nv12(drv, surface) &&
        surface->modifier != DRM_FORMAT_MOD_LINEAR) {
        NV_LOG(NV_LOG_ERROR, "surface modifier 0x%llx is not supported",
               (unsigned long long)surface->modifier);
        return VA_STATUS_ERROR_UNIMPLEMENTED;
    }
    uint32_t va_fourcc = nv_va_fourcc_from_drm(surface->fourcc);
    if (!va_fourcc) {
        return VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT;
    }

    nv_layout layout = {0};
    const rm_region *region = NULL;
    VAStatus status = ensure_presentation_layout(drv, surface, &layout,
                                                 &region);
    if (status != VA_STATUS_SUCCESS) {
        return status;
    }

    int drm_fd = export_drm_fd(drv);
    if (drm_fd < 0) {
        NV_LOG(NV_LOG_ERROR, "failed to open export render node: %s",
               strerror(-drm_fd));
        return VA_STATUS_ERROR_INVALID_DISPLAY;
    }

    int rm_fd = -1;
    int rc = rm_memory_export_fd(region->memory, &rm_fd);
    if (rc) {
        NV_LOG(NV_LOG_ERROR, "failed to export memory object: %s",
               strerror(-rc));
        return VA_STATUS_ERROR_OPERATION_FAILED;
    }
    uint32_t pitch = layout.plane_count ? layout.planes[0].pitch : 0;
    int prime_fd = -1;
    rc = nv_drm_export_memory(drm_fd, rm_fd, layout.allocation_size, pitch,
                              layout.modifier != DRM_FORMAT_MOD_LINEAR,
                              drv->rm->driver.major, &prime_fd);
    close(rm_fd);
    if (rc) {
        NV_LOG(NV_LOG_ERROR, "failed to export dma-buf: %s", strerror(-rc));
        return VA_STATUS_ERROR_OPERATION_FAILED;
    }

    VADRMPRIME3SurfaceDescriptor desc = {0};
    rc = nv_va_export_fill_descriptor(&layout, va_fourcc, flags, prime_fd,
                                      (uint32_t)layout.allocation_size, &desc);
    if (rc) {
        close(prime_fd);
        return rc == -EINVAL ? VA_STATUS_ERROR_INVALID_PARAMETER :
                               VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT;
    }
    if (mem_type == VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_3) {
        *(VADRMPRIME3SurfaceDescriptor *)descriptor = desc;
    } else {
        VADRMPRIMESurfaceDescriptor *out = descriptor;
        *out = (VADRMPRIMESurfaceDescriptor){0};
        out->fourcc = desc.fourcc;
        out->width = desc.width;
        out->height = desc.height;
        out->num_objects = desc.num_objects;
        for (uint32_t i = 0; i < desc.num_objects; ++i) {
            out->objects[i].fd = desc.objects[i].fd;
            out->objects[i].size = desc.objects[i].size;
            out->objects[i].drm_format_modifier =
                desc.objects[i].drm_format_modifier;
        }
        out->num_layers = desc.num_layers;
        for (uint32_t i = 0; i < desc.num_layers; ++i) {
            out->layers[i].drm_format = desc.layers[i].drm_format;
            out->layers[i].num_planes = desc.layers[i].num_planes;
            for (uint32_t p = 0; p < desc.layers[i].num_planes; ++p) {
                out->layers[i].object_index[p] =
                    desc.layers[i].object_index[p];
                out->layers[i].offset[p] = desc.layers[i].offset[p];
                out->layers[i].pitch[p] = desc.layers[i].pitch[p];
            }
        }
    }
    return VA_STATUS_SUCCESS;
}

VAStatus nv_va_export_surface(nv_driver *drv, VASurfaceID surface_id,
                              uint32_t mem_type, uint32_t flags,
                              void *descriptor)
{
    if (!drv || !descriptor) {
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }
    if (mem_type != VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2 &&
        mem_type != VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_3) {
        return VA_STATUS_ERROR_UNSUPPORTED_MEMORY_TYPE;
    }
    nv_surface *surface = nv_va_surface_pool_get(&drv->surfaces, surface_id);
    if (!surface) {
        return VA_STATUS_ERROR_INVALID_SURFACE;
    }
    VAStatus status = build_export(drv, surface, mem_type, flags, descriptor);
    surface_unref(surface);
    return status;
}
