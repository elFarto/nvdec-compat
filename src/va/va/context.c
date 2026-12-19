#include "context.h"

#include <stdlib.h>

#include "driver.h"

VAStatus nv_va_context_pool_create(nv_driver *drv, VAConfigID config_id,
                                   uint32_t width, uint32_t height, int flag,
                                   VAContextID *context)
{
    nv_va_config config;
    VAStatus status = nv_va_config_pool_get(drv, config_id, &config);
    if (status != VA_STATUS_SUCCESS) {
        return status;
    }
    const nv_decode_codec_caps *caps =
        &drv->decode_caps.codecs[config.desc.codec];
    if (width > caps->max_width || height > caps->max_height) {
        return VA_STATUS_ERROR_RESOLUTION_NOT_SUPPORTED;
    }

    nv_va_context *obj = calloc(1, sizeof *obj);
    if (!obj) {
        return VA_STATUS_ERROR_ALLOCATION_FAILED;
    }
    obj->config = config;
    obj->width = width;
    obj->height = height;
    obj->flags = flag;

    pthread_mutex_lock(&drv->lock);
    status = nv_va_pool_insert(&drv->contexts, obj, context);
    pthread_mutex_unlock(&drv->lock);
    if (status != VA_STATUS_SUCCESS) {
        free(obj);
    }
    return status;
}

VAStatus nv_va_context_pool_destroy(nv_driver *drv, VAContextID context)
{
    pthread_mutex_lock(&drv->lock);
    nv_va_context *obj = nv_va_pool_remove(&drv->contexts, context);
    pthread_mutex_unlock(&drv->lock);
    if (!obj) {
        return VA_STATUS_ERROR_INVALID_CONTEXT;
    }
    free(obj);
    return VA_STATUS_SUCCESS;
}
