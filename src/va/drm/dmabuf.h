#ifndef NV_VA_DRM_DMABUF_H
#define NV_VA_DRM_DMABUF_H

#include <stdint.h>

int nv_drm_export_memory(int drm_fd, int rm_fd, uint64_t size, uint32_t pitch,
                         uint32_t driver_major, int *prime_fd_out);

#endif
