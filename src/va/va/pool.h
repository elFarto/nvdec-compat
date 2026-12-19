#ifndef NV_VA_POOL_H
#define NV_VA_POOL_H

#include <stdint.h>

#include <va/va.h>

typedef struct nv_va_slot {
    void *object;
    uint32_t generation;
    uint32_t next;
} nv_va_slot;

/* Zero-initialised. The driver lock protects all lookups and mutations. */
typedef struct nv_va_pool {
    nv_va_slot *slots;
    uint32_t capacity;
    uint32_t first_free;
} nv_va_pool;

VAStatus nv_va_pool_insert(nv_va_pool *pool, void *object, uint32_t *id);
void *nv_va_pool_get(const nv_va_pool *pool, uint32_t id);
void *nv_va_pool_remove(nv_va_pool *pool, uint32_t id);
void nv_va_pool_fini(nv_va_pool *pool, void (*destroy)(void *));

#endif
