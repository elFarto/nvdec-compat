#ifndef NV_VA_DRIVER_H
#define NV_VA_DRIVER_H

#include <pthread.h>
#include <stdint.h>

#include <va/va_backend.h>

#include "config.h"
#include "rm/decode_caps.h"
#include "rm/device.h"

typedef struct nv_driver {
    int drm_fd;
    uint32_t gpu_id;
    uint32_t primary_index;
    uint32_t mig_device;
    uint32_t generic_page_kind;
    uint32_t page_kind_generation;
    uint32_t sector_layout;

    rm_device *rm;
    nv_decode_caps decode_caps;
    nv_va_profiles profiles;
    pthread_mutex_t lock;
} nv_driver;

int nv_driver_open(VADriverContextP ctx, nv_driver **out);
void nv_driver_close(nv_driver *drv);

__attribute__((visibility("default")))
VAStatus __vaDriverInit_1_0(VADriverContextP ctx);

#endif
