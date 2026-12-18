#ifndef NV_VA_DRM_DEVICE_H
#define NV_VA_DRM_DEVICE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct nv_drm_device_info {
    uint32_t gpu_id;
    uint32_t primary_index;
    uint32_t mig_device;
    uint32_t generic_page_kind;
    uint32_t page_kind_generation;
    uint32_t sector_layout;
    bool supports_alloc;
    bool supports_sync_fd;
    bool supports_semsurf;
} nv_drm_device_info;

int nv_drm_driver_name(int fd, char *name, size_t name_size);
int nv_drm_device_info_query(int fd, nv_drm_device_info *out);

#endif
