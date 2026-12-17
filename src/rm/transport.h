#ifndef NV_RM_TRANSPORT_H
#define NV_RM_TRANSPORT_H

#include <stddef.h>
#include <stdint.h>

#include "device.h"
#include "memory.h"

/* Wire-format operations selected once from the driver branch. */
typedef struct rm_abi_ops {
    const char *name;

    int (*alloc)(rm_device *dev, NvHandle parent, NvHandle *handle,
                 uint32_t cls, void *params, uint32_t size);
    int (*control)(rm_device *dev, NvHandle object, uint32_t cmd,
                   void *params, size_t size);
    int (*free)(rm_device *dev, NvHandle parent, NvHandle object);
    int (*map_cpu)(rm_device *dev, enum rm_memory_kind kind,
                   NvHandle memory, uint64_t length,
                   rm_cpu_mapping *out);
    int (*map_dma)(rm_device *dev, NvHandle device, NvHandle dma,
                   NvHandle memory, uint64_t offset, uint64_t length,
                   uint32_t flags, uint64_t *va_out);
    int (*unmap_dma)(rm_device *dev, NvHandle device, NvHandle dma,
                     NvHandle memory, uint32_t flags, uint64_t dma_offset,
                     uint64_t length);
    int (*invalidate_tlb)(rm_device *dev, NvHandle vaspace, bool all);
} rm_abi_ops;

const rm_abi_ops *rm_abi_select(uint32_t branch);

int rm_ioctl_fd(int fd, uint32_t nr, void *arg, size_t size);
int rm_ioctl(rm_device *dev, uint32_t nr, void *arg, size_t size);
int rm_control(rm_device *dev, NvHandle object, uint32_t cmd,
               void *params, size_t size);
int rm_alloc(rm_device *dev, NvHandle parent, NvHandle *handle,
             uint32_t cls, void *params, uint32_t size);
int rm_free(rm_device *dev, NvHandle parent, NvHandle object);

int rm_object_alloc(rm_device *dev, const rm_object *parent,
                    uint32_t cls, void *params, uint32_t size,
                    rm_object *out);
int rm_object_control(rm_object *obj, uint32_t cmd, void *params,
                      size_t size);
void rm_object_free(rm_object *obj);
int rm_object_cpu_map(rm_device *dev, const rm_object *obj,
                      uint64_t length, rm_cpu_mapping *out);

#endif
