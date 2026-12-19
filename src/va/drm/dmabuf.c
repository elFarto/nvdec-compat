#include "dmabuf.h"

#include <drm.h>
#include <errno.h>
#include <fcntl.h>
#include <stddef.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <nvkms-kapi-private.h>
#include <nv-ioctl-numbers.h>
#include <xf86drm.h>

#include "nv_drm.h"

_Static_assert(sizeof(struct NvKmsKapiPrivImportMemoryParams) <= 0x20,
               "R470 import params exceed legacy size");

static int export_handle(int drm_fd, uint32_t handle, int *prime_fd_out)
{
    int prime_fd = -1;
    int rc = drmPrimeHandleToFD(drm_fd, handle, DRM_CLOEXEC | DRM_RDWR,
                                &prime_fd);
    if (rc) {
        rc = -errno;
    }
    struct drm_gem_close release = { .handle = handle };
    if (drmIoctl(drm_fd, DRM_IOCTL_GEM_CLOSE, &release) && !rc) {
        rc = -errno;
    }
    if (rc) {
        if (prime_fd >= 0) {
            close(prime_fd);
        }
        return rc;
    }
    *prime_fd_out = prime_fd;
    return 0;
}

int nv_drm_export_shared(int drm_fd, void *address, uint64_t size, int *prime_fd_out)
{
    struct drm_nvidia_gem_import_userspace_memory_params gem = {
        .size = size, .address = (uintptr_t)address,
    };
    if (drmIoctl(drm_fd, DRM_IOCTL_NVIDIA_GEM_IMPORT_USERSPACE_MEMORY, &gem)) {
        return -errno;
    }
    return export_handle(drm_fd, gem.handle, prime_fd_out);
}

int nv_drm_export_memory(int drm_fd, int rm_fd, uint64_t size, uint32_t pitch,
                         bool block_linear, uint32_t driver_major,
                         int *prime_fd_out)
{
    if (drm_fd < 0 || rm_fd < 0 || !size || !pitch || !prime_fd_out) {
        return -EINVAL;
    }
    struct NvKmsKapiPrivImportMemoryParams layout = {
        .memFd = rm_fd,
        .surfaceParams = {
            .layout = NvKmsSurfaceMemoryLayoutPitch,
        },
    };
    if (block_linear) {
        layout.surfaceParams.layout = NvKmsSurfaceMemoryLayoutBlockLinear;
        layout.surfaceParams.blockLinear.log2GobsPerBlock.y = 1;
        layout.surfaceParams.blockLinear.pitchInBlocks = pitch / 64;
    }
    uint8_t legacy_layout[0x20] = {0};
    const void *params = &layout;
    size_t params_size = sizeof layout;
    if (driver_major == 470) {
        memcpy(legacy_layout, &layout, sizeof layout);
        params = legacy_layout;
        params_size = sizeof legacy_layout;
    }
    struct drm_nvidia_gem_import_nvkms_memory_params gem = {
        .mem_size = size,
        .nvkms_params_ptr = (uintptr_t)params,
        .nvkms_params_size = params_size,
    };
    if (drmIoctl(drm_fd, DRM_IOCTL_NVIDIA_GEM_IMPORT_NVKMS_MEMORY, &gem)) {
        return -errno;
    }
    return export_handle(drm_fd, gem.handle, prime_fd_out);
}
