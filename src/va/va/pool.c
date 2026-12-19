#include "pool.h"

#include <stdlib.h>

#define NV_VA_POOL_INDEX_BITS 16u
#define NV_VA_POOL_LIMIT (1u << NV_VA_POOL_INDEX_BITS)

VAStatus nv_va_pool_insert(nv_va_pool *pool, void *object, uint32_t *id)
{
    if (pool->first_free == pool->capacity) {
        if (pool->capacity == NV_VA_POOL_LIMIT) {
            return VA_STATUS_ERROR_MAX_NUM_EXCEEDED;
        }
        uint32_t capacity = pool->capacity ? pool->capacity * 2 : 16;
        nv_va_slot *slots = realloc(pool->slots, capacity * sizeof *slots);
        if (!slots) {
            return VA_STATUS_ERROR_ALLOCATION_FAILED;
        }
        for (uint32_t i = pool->capacity; i < capacity; ++i) {
            slots[i] = (nv_va_slot){ .generation = 1, .next = i + 1 };
        }
        pool->slots = slots;
        pool->capacity = capacity;
    }

    uint32_t index = pool->first_free;
    nv_va_slot *slot = &pool->slots[index];
    pool->first_free = slot->next;
    slot->object = object;
    *id = (slot->generation << NV_VA_POOL_INDEX_BITS) | index;
    return VA_STATUS_SUCCESS;
}

void *nv_va_pool_get(const nv_va_pool *pool, uint32_t id)
{
    uint32_t index = id & (NV_VA_POOL_LIMIT - 1);
    if (index >= pool->capacity) {
        return NULL;
    }
    const nv_va_slot *slot = &pool->slots[index];
    return slot->generation == (id >> NV_VA_POOL_INDEX_BITS) ?
           slot->object : NULL;
}

void *nv_va_pool_remove(nv_va_pool *pool, uint32_t id)
{
    void *object = nv_va_pool_get(pool, id);
    if (object) {
        uint32_t index = id & (NV_VA_POOL_LIMIT - 1);
        nv_va_slot *slot = &pool->slots[index];
        slot->object = NULL;
        /* Retire exhausted slots instead of reviving stale IDs. */
        if (++slot->generation < UINT16_MAX) {
            slot->next = pool->first_free;
            pool->first_free = index;
        }
    }
    return object;
}

void nv_va_pool_fini(nv_va_pool *pool, void (*destroy)(void *))
{
    for (uint32_t i = 0; i < pool->capacity; ++i) {
        if (pool->slots[i].object) {
            destroy(pool->slots[i].object);
        }
    }
    free(pool->slots);
    *pool = (nv_va_pool){0};
}
