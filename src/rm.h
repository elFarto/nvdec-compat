#ifndef COMPAT_RM_H
#define COMPAT_RM_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <nvos.h>
#include <nv-ioctl.h>
#include <nvlimits.h>

struct rm_device {
    int ctl, gpu_fd;
    uint32_t major_version;
    NvU32 device_instance;
    NvHandle client, device, subdevice;
    nv_ioctl_card_info_t card;
    const char *step;
};

typedef struct {
    void *ptr, *base;
    size_t maplen;
} rm_mapping;

typedef struct {
    nv_ioctl_rm_api_version_t version;
    nv_ioctl_card_info_t cards[NV_MAX_DEVICES];
    uint32_t major_version;
} rm_detect;

int rm_probe(rm_detect *detect);
int rm_ioctl(int fd, unsigned nr, void *arg, size_t size);
int rm_discover(int fd, nv_ioctl_rm_api_version_t *version, nv_ioctl_card_info_t cards[NV_MAX_DEVICES]);
int rm_open(struct rm_device *rm, const rm_detect *detect, uint32_t card_index);
void rm_close(struct rm_device *rm);
int rm_alloc(const struct rm_device *rm, NvHandle parent, NvHandle *handle, NvU32 cls, void *params, NvU32 size);
int rm_control(const struct rm_device *rm, NvHandle object, NvU32 cmd, void *params, NvU32 size);
int rm_map_cpu(const struct rm_device *rm, NvHandle subdevice, NvHandle mem, size_t size, rm_mapping *map);
int rm_sysmem_alloc(const struct rm_device *rm, NvHandle mem, size_t size, NvU32 flags, rm_mapping *map);
int rm_map_memory_dma(const struct rm_device *rm, NvHandle device, NvHandle dma, NvHandle mem, uint64_t offset, uint64_t size, NvU32 flags, uint64_t *va);
int rm_free(const struct rm_device *rm, NvHandle parent, NvHandle object);
const char *rm_error(int rc);

#endif
