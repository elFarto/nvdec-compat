#include "buffer.h"

#include <stdlib.h>
#include <string.h>

#include "driver.h"

void nv_va_buffer_free(void *object)
{
    nv_va_buffer *buffer = object;
    free(buffer->data);
    free(buffer);
}

static bool decode_buffer_type(VABufferType type)
{
    switch (type) {
    case VAPictureParameterBufferType:
    case VAIQMatrixBufferType:
    case VABitPlaneBufferType:
    case VASliceGroupMapBufferType:
    case VASliceParameterBufferType:
    case VASliceDataBufferType:
    case VAProbabilityBufferType:
        return true;
    default:
        return false;
    }
}

VAStatus nv_va_buffer_pool_create(nv_driver *drv, VAContextID context,
                                  VABufferType type, unsigned int size,
                                  unsigned int num_elements, const void *data,
                                  VABufferID *buf_id)
{
    if (!decode_buffer_type(type)) {
        return VA_STATUS_ERROR_UNSUPPORTED_BUFFERTYPE;
    }

    nv_va_buffer *buffer = calloc(1, sizeof *buffer);
    if (!buffer) {
        return VA_STATUS_ERROR_ALLOCATION_FAILED;
    }
    buffer->data = calloc(num_elements, size);
    if (!buffer->data) {
        free(buffer);
        return VA_STATUS_ERROR_ALLOCATION_FAILED;
    }
    if (data) {
        memcpy(buffer->data, data, (size_t)size * num_elements);
    }
    buffer->context = context;
    buffer->type = type;
    buffer->size = size;
    buffer->count = num_elements;
    buffer->capacity = num_elements;

    VAStatus status = VA_STATUS_ERROR_INVALID_CONTEXT;
    pthread_mutex_lock(&drv->lock);
    if (nv_va_pool_get(&drv->contexts, context)) {
        status = nv_va_pool_insert(drv, &drv->buffers, buffer, buf_id);
    }
    pthread_mutex_unlock(&drv->lock);
    if (status != VA_STATUS_SUCCESS) {
        nv_va_buffer_free(buffer);
    }
    return status;
}

VAStatus nv_va_buffer_pool_set_count(nv_driver *drv, VABufferID buf_id,
                                     unsigned int num_elements)
{
    VAStatus status = VA_STATUS_SUCCESS;
    pthread_mutex_lock(&drv->lock);
    nv_va_buffer *buffer = nv_va_pool_get(&drv->buffers, buf_id);
    if (!buffer) {
        status = VA_STATUS_ERROR_INVALID_BUFFER;
    } else if (num_elements > buffer->capacity) {
        status = VA_STATUS_ERROR_INVALID_PARAMETER;
    } else {
        buffer->count = num_elements;
    }
    pthread_mutex_unlock(&drv->lock);
    return status;
}

VAStatus nv_va_buffer_pool_map(nv_driver *drv, VABufferID buf_id, void **pbuf)
{
    VAStatus status = VA_STATUS_SUCCESS;
    pthread_mutex_lock(&drv->lock);
    nv_va_buffer *buffer = nv_va_pool_get(&drv->buffers, buf_id);
    if (!buffer) {
        status = VA_STATUS_ERROR_INVALID_BUFFER;
    } else if (buffer->maps == UINT32_MAX) {
        status = VA_STATUS_ERROR_MAX_NUM_EXCEEDED;
    } else {
        ++buffer->maps;
        *pbuf = buffer->data;
    }
    pthread_mutex_unlock(&drv->lock);
    return status;
}

VAStatus nv_va_buffer_pool_unmap(nv_driver *drv, VABufferID buf_id)
{
    VAStatus status = VA_STATUS_SUCCESS;
    pthread_mutex_lock(&drv->lock);
    nv_va_buffer *buffer = nv_va_pool_get(&drv->buffers, buf_id);
    if (!buffer || !buffer->maps) {
        status = VA_STATUS_ERROR_INVALID_BUFFER;
    } else {
        --buffer->maps;
    }
    pthread_mutex_unlock(&drv->lock);
    return status;
}

VAStatus nv_va_buffer_pool_info(nv_driver *drv, VABufferID buf_id,
                                VABufferType *type, unsigned int *size,
                                unsigned int *num_elements)
{
    pthread_mutex_lock(&drv->lock);
    const nv_va_buffer *buffer = nv_va_pool_get(&drv->buffers, buf_id);
    if (!buffer) {
        pthread_mutex_unlock(&drv->lock);
        return VA_STATUS_ERROR_INVALID_BUFFER;
    }
    *type = buffer->type;
    *size = buffer->size;
    *num_elements = buffer->count;
    pthread_mutex_unlock(&drv->lock);
    return VA_STATUS_SUCCESS;
}

VAStatus nv_va_buffer_pool_destroy(nv_driver *drv, VABufferID buffer_id)
{
    pthread_mutex_lock(&drv->lock);
    nv_va_buffer *buffer = nv_va_pool_get(&drv->buffers, buffer_id);
    if (!buffer || buffer->maps) {
        VAStatus status = buffer ? VA_STATUS_ERROR_OPERATION_FAILED :
                                   VA_STATUS_ERROR_INVALID_BUFFER;
        pthread_mutex_unlock(&drv->lock);
        return status;
    }
    nv_va_pool_remove(&drv->buffers, buffer_id);
    pthread_mutex_unlock(&drv->lock);
    nv_va_buffer_free(buffer);
    return VA_STATUS_SUCCESS;
}
