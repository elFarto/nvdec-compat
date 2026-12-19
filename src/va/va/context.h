#ifndef NV_VA_CONTEXT_H
#define NV_VA_CONTEXT_H

#include <stdint.h>

#include <va/va.h>

#include "config.h"

typedef struct nv_va_context {
    nv_va_config config;
    uint32_t width, height;
    int flags;
} nv_va_context;

VAStatus nv_va_context_pool_create(nv_driver *drv, VAConfigID config_id,
                                   uint32_t width, uint32_t height, int flag,
                                   VAContextID *context);
VAStatus nv_va_context_pool_destroy(nv_driver *drv, VAContextID context);

#endif
