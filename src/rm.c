#include "rm.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <class/cl0000.h>
#include <class/cl003e.h>
#include <class/cl0080.h>
#include <class/cl2080.h>
#include <ctrl/ctrl0000/ctrl0000gpu.h>
#include <nv-ioctl-numbers.h>
#include <nv_escape.h>
#include <nv-unix-nvos-params-wrappers.h>

_Static_assert(sizeof(NVOS64_PARAMETERS) == 48, "RM allocation envelope");
_Static_assert(sizeof(NVOS46_PARAMETERS) == 64 &&
               offsetof(NVOS46_PARAMETERS, dmaOffset) == 0x30, "RM DMA map ABI");
_Static_assert(sizeof(nv_ioctl_nvos33_parameters_with_fd) == 56 &&
               sizeof(nv_ioctl_nvos02_parameters_with_fd) == 56, "RM Linux map ABI");

int rm_ioctl(int fd, unsigned nr, void *arg, size_t size)
{
    int ret;
    do {
        ret = ioctl(fd, _IOC(_IOC_READ | _IOC_WRITE, NV_IOCTL_MAGIC, nr, size), arg);
    } while (ret < 0 && errno == EINTR);
    return ret < 0 ? -errno : 0;
}

int rm_discover(int fd, nv_ioctl_rm_api_version_t *version, nv_ioctl_card_info_t cards[NV_MAX_DEVICES])
{
    int rc = rm_ioctl(fd, NV_ESC_CHECK_VERSION_STR, version, sizeof(*version));
    if (rc)
        return rc;
    if (!version->versionString[0]) {
        FILE *module_version = fopen("/sys/module/nvidia/version", "r");
        if (module_version) {
            if (fgets(version->versionString, sizeof version->versionString, module_version))
                version->versionString[strcspn(version->versionString, "\r\n")] = 0;
            fclose(module_version);
        }
    }
    return rm_ioctl(fd, NV_ESC_CARD_INFO, cards, sizeof(*cards) * NV_MAX_DEVICES);
}

static int alloc_for_driver(int fd, unsigned branch, NvHandle client, NvHandle parent,
                            NvHandle *handle, NvU32 cls, void *params, NvU32 size)
{
    NVOS64_PARAMETERS args = {
        .hRoot = client, .hObjectParent = parent, .hObjectNew = *handle,
        .hClass = cls, .pAllocParms = (NvP64)params, .paramsSize = size,
    };
    /* The direct VA-API backend records the old envelope sizes/status offsets. */
    _Static_assert(offsetof(NVOS64_PARAMETERS, paramsSize) == 32 &&
                   offsetof(NVOS64_PARAMETERS, flags) == 36, "legacy RM status offsets");
    if (branch < 535)
        args.paramsSize = 0;
    size_t envelope = branch < 535 ? offsetof(NVOS64_PARAMETERS, status) : sizeof args;
    int rc = rm_ioctl(fd, NV_ESC_RM_ALLOC, &args, envelope);
    NvU32 status = branch < 525 ? args.paramsSize : branch < 535 ? args.flags : args.status;
    if (!rc && !status)
        *handle = args.hObjectNew;
    return rc ? rc : (int)status;
}

int rm_alloc(const struct rm_device *rm, NvHandle parent, NvHandle *handle, NvU32 cls,
             void *params, NvU32 size)
{
    return alloc_for_driver(rm->ctl, rm->branch, rm->client, parent, handle, cls, params, size);
}

int rm_control(int fd, NvHandle client, NvHandle object, NvU32 cmd, void *params, NvU32 size)
{
    NVOS54_PARAMETERS args = {
        .hClient = client, .hObject = object, .cmd = cmd, .params = (NvP64)params,
        .paramsSize = size,
    };
    int rc = rm_ioctl(fd, NV_ESC_RM_CONTROL, &args, sizeof args);
    return rc ? rc : (int)args.status;
}

int rm_free(int fd, NvHandle client, NvHandle parent, NvHandle object)
{
    NVOS00_PARAMETERS args = { .hRoot = client, .hObjectParent = parent, .hObjectOld = object };
    int rc = rm_ioctl(fd, NV_ESC_RM_FREE, &args, sizeof args);
    return rc ? rc : (int)args.status;
}

static int open_gpu(unsigned minor)
{
    char path[64];
    snprintf(path, sizeof path, "/dev/nvidia%u", minor);
    return open(path, O_RDWR | O_CLOEXEC);
}

int rm_open(struct rm_device *rm, const nv_ioctl_card_info_t *card, unsigned branch)
{
    *rm = (struct rm_device){ .ctl = -1, .gpu_fd = -1, .branch = branch, .card = *card };
    rm->step = "select RM version";
    if (branch < 470)
        return -ENOTSUP;
    rm->step = "open control";
    rm->ctl = open("/dev/nvidiactl", O_RDWR | O_CLOEXEC);
    if (rm->ctl < 0)
        return -errno;
    rm->step = "open GPU";
    rm->gpu_fd = open_gpu(card->minor_number);
    if (rm->gpu_fd < 0)
        return -errno;
    nv_ioctl_register_fd_t reg = { .ctl_fd = rm->ctl };
    rm->step = "register GPU fd";
    int rc = rm_ioctl(rm->gpu_fd, NV_ESC_REGISTER_FD, &reg, sizeof reg);
    if (rc)
        return rc;
    rm->step = "allocate client";
    rc = alloc_for_driver(rm->ctl, branch, 0, 0, &rm->client, NV01_ROOT, NULL, 0);
    if (rc)
        return rc;
    NV0000_CTRL_GPU_GET_ID_INFO_V2_PARAMS id = { .gpuId = card->gpu_id };
    rm->step = "query RM device instance";
    rc = rm_control(rm->ctl, rm->client, rm->client, NV0000_CTRL_CMD_GPU_GET_ID_INFO_V2, &id, sizeof id);
    if (rc)
        return rc;
    rm->device_instance = id.deviceInstance;
    NV0080_ALLOC_PARAMETERS device = { .deviceId = id.deviceInstance };
    rm->step = "allocate device";
    rm->device = 1;
    rc = alloc_for_driver(rm->ctl, branch, rm->client, rm->client, &rm->device, NV01_DEVICE_0, &device, sizeof device);
    if (rc)
        return rc;
    NV2080_ALLOC_PARAMETERS sub = { .subDeviceId = id.subDeviceInstance };
    rm->step = "allocate subdevice";
    rm->subdevice = 3;
    return alloc_for_driver(rm->ctl, branch, rm->client, rm->device, &rm->subdevice, NV20_SUBDEVICE_0, &sub, sizeof sub);
}

void rm_close(struct rm_device *rm)
{
    if (rm->client)
        rm_free(rm->ctl, rm->client, rm->client, rm->client);
    if (rm->gpu_fd >= 0)
        close(rm->gpu_fd);
    if (rm->ctl >= 0)
        close(rm->ctl);
}

static int map_fd(int fd, uint64_t cookie, size_t size, rm_mapping *map)
{
    size_t page = (size_t)sysconf(_SC_PAGESIZE);
    size_t offset = cookie % page;
    size_t length = (offset + size + page - 1) / page * page;
    void *base = mmap(NULL, length, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (base == MAP_FAILED)
        return -errno;
    *map = (rm_mapping){ .ptr = (char *)base + offset, .base = base, .maplen = length };
    return 0;
}

int rm_map_cpu(int ctl, int minor, NvHandle client, NvHandle subdevice, NvHandle mem, size_t size, rm_mapping *map)
{
    int fd = open_gpu(minor);
    if (fd < 0)
        return -errno;
    nv_ioctl_nvos33_parameters_with_fd args = {
        .params = { .hClient = client, .hDevice = subdevice, .hMemory = mem, .length = size },
        .fd = fd,
    };
    int rc = rm_ioctl(ctl, NV_ESC_RM_MAP_MEMORY, &args, sizeof args);
    if (!rc)
        rc = args.params.status ? (int)args.params.status : map_fd(fd, (uintptr_t)args.params.pLinearAddress, size, map);
    close(fd);
    return rc;
}

int rm_sysmem_alloc(int gpu, NvHandle client, NvHandle device, NvHandle mem, size_t size, NvU32 flags, rm_mapping *map)
{
    int fd = open("/dev/nvidiactl", O_RDWR | O_CLOEXEC);
    if (fd < 0)
        return -errno;
    nv_ioctl_nvos02_parameters_with_fd args = {
        .params = { .hRoot = client, .hObjectParent = device, .hObjectNew = mem,
                    .hClass = NV01_MEMORY_SYSTEM, .flags = flags, .limit = size - 1 },
        .fd = fd,
    };
    int rc = rm_ioctl(gpu, NV_ESC_RM_ALLOC_MEMORY, &args, sizeof args);
    if (!rc)
        rc = (int)args.params.status;
    if (!rc && map)
        rc = map_fd(fd, 0, size, map);
    close(fd);
    return rc;
}

int rm_map_memory_dma(const struct rm_device *rm, NvHandle device, NvHandle dma, NvHandle mem,
                      uint64_t offset, uint64_t size, NvU32 flags, uint64_t *va)
{
    NvHandle client = rm->client;
    int fd = rm->ctl;
    if (rm->branch == 470) {
        /* NVOS46 before flags2 and kindOverride. */
        struct {
            NvHandle hClient, hDevice, hDma, hMemory;
            NvU64 offset, length;
            NvU32 flags;
            NvU64 dmaOffset;
            NvU32 status;
        } legacy = { .hClient = client, .hDevice = device, .hDma = dma, .hMemory = mem,
                     .offset = offset, .length = size, .flags = flags };
        _Static_assert(sizeof legacy == 56 && offsetof(typeof(legacy), dmaOffset) == 40, "R470 DMA map ABI");
        int rc = rm_ioctl(fd, NV_ESC_RM_MAP_MEMORY_DMA, &legacy, sizeof legacy);
        if (!rc && !legacy.status)
            *va = legacy.dmaOffset;
        return rc ? rc : (int)legacy.status;
    }
    NVOS46_PARAMETERS args = {
        .hClient = client, .hDevice = device, .hDma = dma, .hMemory = mem,
        .offset = offset, .length = size, .flags = flags,
    };
    int rc = rm_ioctl(fd, NV_ESC_RM_MAP_MEMORY_DMA, &args, sizeof args);
    if (!rc && !args.status)
        *va = args.dmaOffset;
    return rc ? rc : (int)args.status;
}

const char *rm_error(int rc)
{
    if (rc <= 0)
        return rc ? strerror(-rc) : "OK";
    switch ((NvU32)rc) {
#define NV_STATUS_CODE(name, value, description) case value: return #name;
#include <nvstatuscodes.h>
#undef NV_STATUS_CODE
    default: return "unknown RM status";
    }
}
