#include "device.h"

#include <drm.h>
#include <errno.h>
#include <string.h>
#include <sys/ioctl.h>

#define NV_DRM_GET_DEV_INFO 0x03
#define NV_DRM_IOCTL_GET_DEV_INFO_470 \
    DRM_IOWR(DRM_COMMAND_BASE + NV_DRM_GET_DEV_INFO, nv_drm_dev_info_470)
#define NV_DRM_IOCTL_GET_DEV_INFO_545 \
    DRM_IOWR(DRM_COMMAND_BASE + NV_DRM_GET_DEV_INFO, nv_drm_dev_info_545)
#define NV_DRM_IOCTL_GET_DEV_INFO_575 \
    DRM_IOWR(DRM_COMMAND_BASE + NV_DRM_GET_DEV_INFO, nv_drm_dev_info_575)

typedef struct nv_drm_dev_info_470 {
    uint32_t gpu_id;
    uint32_t primary_index;
    uint32_t generic_page_kind;
    uint32_t page_kind_generation;
    uint32_t sector_layout;
} nv_drm_dev_info_470;

typedef struct nv_drm_dev_info_545 {
    uint32_t gpu_id;
    uint32_t primary_index;
    uint32_t supports_alloc;
    uint32_t generic_page_kind;
    uint32_t page_kind_generation;
    uint32_t sector_layout;
    uint32_t supports_sync_fd;
    uint32_t supports_semsurf;
} nv_drm_dev_info_545;

typedef struct nv_drm_dev_info_575 {
    uint32_t gpu_id;
    uint32_t mig_device;
    uint32_t primary_index;
    uint32_t supports_alloc;
    uint32_t generic_page_kind;
    uint32_t page_kind_generation;
    uint32_t sector_layout;
    uint32_t supports_sync_fd;
    uint32_t supports_semsurf;
} nv_drm_dev_info_575;

_Static_assert(sizeof(nv_drm_dev_info_470) == 20, "R470 dev info size");
_Static_assert(sizeof(nv_drm_dev_info_545) == 32, "R545 dev info size");
_Static_assert(sizeof(nv_drm_dev_info_575) == 36, "R575 dev info size");

static int query_575(int fd, nv_drm_device_info *out)
{
    nv_drm_dev_info_575 info = {0};
    if (ioctl(fd, NV_DRM_IOCTL_GET_DEV_INFO_575, &info) != 0) {
        return -errno;
    }
    *out = (nv_drm_device_info){
        .gpu_id = info.gpu_id,
        .primary_index = info.primary_index,
        .mig_device = info.mig_device,
        .generic_page_kind = info.generic_page_kind,
        .page_kind_generation = info.page_kind_generation,
        .sector_layout = info.sector_layout,
        .supports_alloc = info.supports_alloc != 0,
        .supports_sync_fd = info.supports_sync_fd != 0,
        .supports_semsurf = info.supports_semsurf != 0,
    };
    return 0;
}

static int query_545(int fd, nv_drm_device_info *out)
{
    nv_drm_dev_info_545 info = {0};
    if (ioctl(fd, NV_DRM_IOCTL_GET_DEV_INFO_545, &info) != 0) {
        return -errno;
    }
    *out = (nv_drm_device_info){
        .gpu_id = info.gpu_id,
        .primary_index = info.primary_index,
        .generic_page_kind = info.generic_page_kind,
        .page_kind_generation = info.page_kind_generation,
        .sector_layout = info.sector_layout,
        .supports_alloc = info.supports_alloc != 0,
        .supports_sync_fd = info.supports_sync_fd != 0,
        .supports_semsurf = info.supports_semsurf != 0,
    };
    return 0;
}

static int query_470(int fd, nv_drm_device_info *out)
{
    nv_drm_dev_info_470 info = {0};
    if (ioctl(fd, NV_DRM_IOCTL_GET_DEV_INFO_470, &info) != 0) {
        return -errno;
    }
    *out = (nv_drm_device_info){
        .gpu_id = info.gpu_id,
        .primary_index = info.primary_index,
        .generic_page_kind = info.generic_page_kind,
        .page_kind_generation = info.page_kind_generation,
        .sector_layout = info.sector_layout,
    };
    return 0;
}

int nv_drm_driver_name(int fd, char *name, size_t name_size)
{
    if (fd < 0 || !name || name_size == 0) {
        return -EINVAL;
    }

    drm_version_t version = {0};
    if (ioctl(fd, DRM_IOCTL_VERSION, &version) != 0) {
        return -errno;
    }
    if (version.name_len == 0 || version.name_len >= name_size) {
        return -ENAMETOOLONG;
    }

    version = (drm_version_t){
        .name = name,
        .name_len = name_size - 1,
    };
    if (ioctl(fd, DRM_IOCTL_VERSION, &version) != 0) {
        return -errno;
    }
    name[name_size - 1] = '\0';
    return 0;
}

int nv_drm_device_info_query(int fd, nv_drm_device_info *out)
{
    if (fd < 0 || !out) {
        return -EINVAL;
    }
    *out = (nv_drm_device_info){0};

    int rc = query_575(fd, out);
    if (rc == 0) {
        return 0;
    }
    int first_rc = rc;
    rc = query_545(fd, out);
    if (rc == 0) {
        return 0;
    }
    rc = query_470(fd, out);
    if (rc == 0) {
        return 0;
    }
    return first_rc ? first_rc : rc;
}
