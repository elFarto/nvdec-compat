#ifndef NV_VA_DRM_DMABUF_H
#define NV_VA_DRM_DMABUF_H

#include <stdbool.h>
#include <stdint.h>

int nv_drm_export_shared(int drm_fd, void *address, uint64_t size, int *prime_fd_out);
int nv_drm_export_memory(int drm_fd, int rm_fd, uint64_t size, uint32_t pitch,
                         bool block_linear, uint32_t driver_major,
                         int *prime_fd_out);

#endif
