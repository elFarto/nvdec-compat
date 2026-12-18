#include "transport.h"

#include <errno.h>
#include <fcntl.h>
#include <stddef.h>
#include <stdio.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <class/cl003e.h>
#include <nv-ioctl-numbers.h>
#include <nv_escape.h>
#include <nv-unix-nvos-params-wrappers.h>
#include <ctrl/ctrl0080/ctrl0080dma.h>
#include <ctrl/ctrla06f/ctrla06fgpfifo.h>

_Static_assert(sizeof(NVOS64_PARAMETERS) == 48, "RM allocation envelope");
_Static_assert(offsetof(NVOS64_PARAMETERS, paramsSize) == 32 &&
               offsetof(NVOS64_PARAMETERS, flags) == 36,
               "legacy RM status offsets");
_Static_assert(sizeof(NVOS46_PARAMETERS) == 64 &&
               offsetof(NVOS46_PARAMETERS, dmaOffset) == 0x30, "RM DMA map ABI");
_Static_assert(sizeof(nv_ioctl_nvos33_parameters_with_fd) == 56 &&
               sizeof(nv_ioctl_nvos02_parameters_with_fd) == 56, "RM Linux map ABI");

typedef struct rm_dma_map_legacy {
    NvHandle hClient, hDevice, hDma, hMemory;
    uint64_t offset, length;
    uint32_t flags;
    uint64_t dmaOffset;
    uint32_t status;
} rm_dma_map_legacy;

_Static_assert(sizeof(rm_dma_map_legacy) == 56 &&
               offsetof(rm_dma_map_legacy, dmaOffset) == 40,
               "R470 DMA map ABI");

int rm_ioctl_fd(int fd, uint32_t nr, void *arg, size_t size)
{
    int ret;
    do {
        ret = ioctl(fd, _IOC(_IOC_READ | _IOC_WRITE, NV_IOCTL_MAGIC, nr, size), arg);
    } while (ret < 0 && errno == EINTR);
    return ret < 0 ? -errno : 0;
}

int rm_ioctl(rm_device *dev, uint32_t nr, void *arg, size_t size)
{
    if (!dev) {
        return -EINVAL;
    }
    return rm_ioctl_fd(dev->ctl_fd, nr, arg, size);
}

static int alloc_common(rm_device *dev, NvHandle parent, NvHandle *handle,
                        uint32_t cls, void *params, uint32_t size)
{
    if (!dev || !handle) {
        return -EINVAL;
    }
    NVOS64_PARAMETERS args = {
        .hRoot = dev->client,
        .hObjectParent = parent,
        .hObjectNew = 0,
        .hClass = cls,
        .pAllocParms = (NvP64)params,
        .paramsSize = size,
    };
    if (dev->driver.major < 535) {
        args.paramsSize = 0;
    }
    size_t envelope = dev->driver.major < 535 ?
                      offsetof(NVOS64_PARAMETERS, status) : sizeof args;
    int rc = rm_ioctl_fd(dev->ctl_fd, NV_ESC_RM_ALLOC, &args, envelope);
    uint32_t status = dev->driver.major < 525 ? args.paramsSize :
                      dev->driver.major < 535 ? args.flags : args.status;
    if (!rc && !status) {
        *handle = args.hObjectNew;
    }
    return rc ? rc : (int)status;
}

static int control_common(rm_device *dev, NvHandle object, uint32_t cmd,
                          void *params, size_t size)
{
    if (!dev) {
        return -EINVAL;
    }
    NVOS54_PARAMETERS args = {
        .hClient = dev->client,
        .hObject = object,
        .cmd = cmd,
        .params = (NvP64)params,
        .paramsSize = (uint32_t)size,
    };
    int rc = rm_ioctl_fd(dev->ctl_fd, NV_ESC_RM_CONTROL, &args, sizeof args);
    return rc ? rc : (int)args.status;
}

static int control_470(rm_device *dev, NvHandle object, uint32_t cmd,
                       void *params, size_t size)
{
    /* R470 checks the exact GPFIFO schedule payload length. */
    if (cmd == NVA06F_CTRL_CMD_GPFIFO_SCHEDULE) {
        size = offsetof(NVA06F_CTRL_GPFIFO_SCHEDULE_PARAMS, bSkipEnable);
    }
    return control_common(dev, object, cmd, params, size);
}

static int free_common(rm_device *dev, NvHandle parent, NvHandle object)
{
    if (!dev || !object) {
        return -EINVAL;
    }
    NVOS00_PARAMETERS args = {
        .hRoot = dev->client,
        .hObjectParent = parent,
        .hObjectOld = object,
    };
    int rc = rm_ioctl_fd(dev->ctl_fd, NV_ESC_RM_FREE, &args, sizeof args);
    return rc ? rc : (int)args.status;
}

static int open_gpu_fd(const rm_device *dev)
{
    char path[64];
    snprintf(path, sizeof path, "/dev/nvidia%u", dev->card.minor_number);
    return open(path, O_RDWR | O_CLOEXEC);
}

static int map_fd(int fd, uint64_t cookie, size_t size, rm_cpu_mapping *map)
{
    if (!map || !size) {
        return -EINVAL;
    }
    size_t page = (size_t)sysconf(_SC_PAGESIZE);
    if (!page) {
        return -EINVAL;
    }
    size_t offset = (size_t)(cookie % page);
    if (size > SIZE_MAX - offset - (page - 1)) {
        return -EOVERFLOW;
    }
    size_t length = (offset + size + page - 1) / page * page;
    void *base = mmap(NULL, length, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (base == MAP_FAILED) {
        return -errno;
    }
    *map = (rm_cpu_mapping){
        .ptr = (char *)base + offset,
        .base = base,
        .maplen = length,
    };
    return 0;
}

static int map_cpu_common(rm_device *dev, enum rm_memory_kind kind,
                          NvHandle memory, uint64_t length,
                          rm_cpu_mapping *out)
{
    if (!dev || !out || !length || length > SIZE_MAX) {
        return -EINVAL;
    }
    int fd;
    if (kind == RM_MEMORY_SYSTEM) {
        fd = open("/dev/nvidiactl", O_RDWR | O_CLOEXEC);
    } else {
        fd = open_gpu_fd(dev);
    }
    if (fd < 0) {
        return -errno;
    }

    nv_ioctl_nvos33_parameters_with_fd args = {
        .params = {
            .hClient = dev->client,
            .hDevice = dev->subdevice,
            .hMemory = memory,
            .length = length,
        },
        .fd = fd,
    };
    int rc = rm_ioctl_fd(dev->ctl_fd, NV_ESC_RM_MAP_MEMORY, &args, sizeof args);
    if (!rc) {
        rc = args.params.status ? (int)args.params.status :
             map_fd(fd, (uintptr_t)args.params.pLinearAddress, (size_t)length, out);
    }
    close(fd);
    return rc;
}

static int map_dma_common(rm_device *dev, NvHandle device, NvHandle dma,
                          NvHandle memory, uint64_t offset, uint64_t length,
                          uint32_t flags, uint64_t *va_out)
{
    if (!dev || !va_out || !length) {
        return -EINVAL;
    }

    if (dev->driver.major < 580) {
        /* NVOS46 before flags2 and kindOverride (R470 family). */
        rm_dma_map_legacy legacy = {
            .hClient = dev->client,
            .hDevice = device,
            .hDma = dma,
            .hMemory = memory,
            .offset = offset,
            .length = length,
            .flags = flags,
            .dmaOffset = 0,
        };
        int rc = rm_ioctl_fd(dev->ctl_fd, NV_ESC_RM_MAP_MEMORY_DMA,
                             &legacy, sizeof legacy);
        if (!rc && !legacy.status) {
            *va_out = legacy.dmaOffset;
        }
        return rc ? rc : (int)legacy.status;
    }

    NVOS46_PARAMETERS args = {
        .hClient = dev->client,
        .hDevice = device,
        .hDma = dma,
        .hMemory = memory,
        .offset = offset,
        .length = length,
        .flags = flags,
        .dmaOffset = 0,
    };
    int rc = rm_ioctl_fd(dev->ctl_fd, NV_ESC_RM_MAP_MEMORY_DMA,
                         &args, sizeof args);
    if (!rc && !args.status) {
        *va_out = args.dmaOffset;
    }
    return rc ? rc : (int)args.status;
}

static int unmap_dma_common(rm_device *dev, NvHandle device,
                            NvHandle dma, NvHandle memory, uint32_t flags,
                            uint64_t dma_offset, uint64_t length)
{
    if (!dev) {
        return -EINVAL;
    }
    NVOS47_PARAMETERS args = {
        .hClient = dev->client,
        .hDevice = device,
        .hDma = dma,
        .hMemory = memory,
        .flags = flags,
        .dmaOffset = dma_offset,
        .size = length,
    };
    int rc = rm_ioctl_fd(dev->ctl_fd, NV_ESC_RM_UNMAP_MEMORY_DMA,
                         &args, sizeof args);
    return rc ? rc : (int)args.status;
}

static int invalidate_tlb_common(rm_device *dev, NvHandle vaspace,
                                 bool all)
{
    if (!dev) {
        return -EINVAL;
    }
    NV0080_CTRL_DMA_INVALIDATE_TLB_PARAMS args = {
        .hVASpace = all ? 0 : vaspace,
        .flags = all ? DRF_DEF(0080, _CTRL_DMA_INVALIDATE_TLB, _ALL, _TRUE) :
                       DRF_DEF(0080, _CTRL_DMA_INVALIDATE_TLB, _ALL, _FALSE),
    };
    return control_common(dev, dev->device, NV0080_CTRL_CMD_DMA_INVALIDATE_TLB,
                          &args, sizeof args);
}

static const rm_abi_ops abi_470 = {
    .name = "R470",
    .alloc = alloc_common,
    .control = control_470,
    .free = free_common,
    .map_cpu = map_cpu_common,
    .map_dma = map_dma_common,
    .unmap_dma = unmap_dma_common,
    .invalidate_tlb = invalidate_tlb_common,
};

static const rm_abi_ops abi_580 = {
    .name = "R580",
    .alloc = alloc_common,
    .control = control_common,
    .free = free_common,
    .map_cpu = map_cpu_common,
    .map_dma = map_dma_common,
    .unmap_dma = unmap_dma_common,
    .invalidate_tlb = invalidate_tlb_common,
};

static const rm_abi_ops abi_610 = {
    .name = "R610",
    .alloc = alloc_common,
    .control = control_common,
    .free = free_common,
    .map_cpu = map_cpu_common,
    .map_dma = map_dma_common,
    .unmap_dma = unmap_dma_common,
    .invalidate_tlb = invalidate_tlb_common,
};

const rm_abi_ops *rm_abi_select(uint32_t branch)
{
    switch (branch) {
    case 470:
        return &abi_470;
    case 580:
    case 590:
    case 595:
        return &abi_580;
    case 610:
    case 615:
    case 620:
        return &abi_610;
    default:
        return NULL;
    }
}

int rm_alloc(rm_device *dev, NvHandle parent, NvHandle *handle,
             uint32_t cls, void *params, uint32_t size)
{
    if (!dev || !dev->backend.abi || !dev->backend.abi->alloc) {
        return -ENOTSUP;
    }
    return dev->backend.abi->alloc(dev, parent, handle, cls, params, size);
}

int rm_control(rm_device *dev, NvHandle object, uint32_t cmd,
               void *params, size_t size)
{
    if (!dev || !dev->backend.abi || !dev->backend.abi->control) {
        return -ENOTSUP;
    }
    return dev->backend.abi->control(dev, object, cmd, params, size);
}

int rm_free(rm_device *dev, NvHandle parent, NvHandle object)
{
    if (!dev || !dev->backend.abi || !dev->backend.abi->free) {
        return -ENOTSUP;
    }
    return dev->backend.abi->free(dev, parent, object);
}

int rm_object_alloc(rm_device *dev, const rm_object *parent,
                    uint32_t cls, void *params, uint32_t size,
                    rm_object *out)
{
    if (!dev || !out) {
        return -EINVAL;
    }
    NvHandle parent_handle = parent ? parent->handle : dev->device;
    NvHandle handle = 0;
    int rc = rm_alloc(dev, parent_handle, &handle, cls, params, size);
    if (rc) {
        return rc;
    }
    *out = (rm_object){
        .dev = dev,
        .parent = parent_handle,
        .handle = handle,
        .cls = cls,
    };
    return 0;
}

int rm_object_control(rm_object *obj, uint32_t cmd, void *params,
                      size_t size)
{
    if (!obj || !obj->dev || !obj->handle) {
        return -EINVAL;
    }
    return rm_control(obj->dev, obj->handle, cmd, params, size);
}

void rm_object_free(rm_object *obj)
{
    if (!obj || !obj->dev || !obj->handle) {
        return;
    }
    rm_free(obj->dev, obj->parent, obj->handle);
    obj->handle = 0;
}

int rm_object_cpu_map(rm_device *dev, const rm_object *obj,
                      uint64_t length, rm_cpu_mapping *out)
{
    if (!dev || !obj || !obj->handle || !out) {
        return -EINVAL;
    }
    if (!dev->backend.abi || !dev->backend.abi->map_cpu) {
        return -ENOTSUP;
    }
    return dev->backend.abi->map_cpu(dev, RM_MEMORY_LOCAL, obj->handle,
                                     length, out);
}
