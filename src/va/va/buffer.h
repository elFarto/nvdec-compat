#ifndef NV_VA_BUFFER_H
#define NV_VA_BUFFER_H

#include <stdint.h>

#include <va/va.h>

typedef struct nv_va_buffer {
    VAContextID context;
    VABufferType type;
    uint32_t size, count, capacity;
    uint32_t maps;
    void *data;
} nv_va_buffer;

typedef struct nv_driver nv_driver;

void nv_va_buffer_free(void *object);

VAStatus nv_va_buffer_pool_create(nv_driver *drv, VAContextID context,
                                  VABufferType type, unsigned int size,
                                  unsigned int num_elements, const void *data,
                                  VABufferID *buf_id);
VAStatus nv_va_buffer_pool_set_count(nv_driver *drv, VABufferID buf_id,
                                     unsigned int num_elements);
VAStatus nv_va_buffer_pool_map(nv_driver *drv, VABufferID buf_id, void **pbuf);
VAStatus nv_va_buffer_pool_unmap(nv_driver *drv, VABufferID buf_id);
VAStatus nv_va_buffer_pool_info(nv_driver *drv, VABufferID buf_id,
                                VABufferType *type, unsigned int *size,
                                unsigned int *num_elements);
VAStatus nv_va_buffer_pool_destroy(nv_driver *drv, VABufferID buffer_id);

#endif
