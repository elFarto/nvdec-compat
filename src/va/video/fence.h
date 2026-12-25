#ifndef NV_FENCE_H
#define NV_FENCE_H

#include <stdbool.h>
#include <stdint.h>

#include "rm/semaphore.h"

/* A point on a GPU semaphore timeline. The fence retains the semaphore
 * storage, so it remains valid after the submitting channel is destroyed. */
typedef struct nv_fence {
   rm_semaphore* semaphore;
   uint32_t slot;
   uint32_t value;
} nv_fence;

bool nv_fence_valid(const nv_fence* fence);
int nv_fence_assign(nv_fence* fence, rm_semaphore* semaphore, uint32_t slot, uint32_t value);
int nv_fence_copy(nv_fence* dst, const nv_fence* src);
int nv_fence_address(const nv_fence* fence, uint64_t* address);
int nv_fence_complete(const nv_fence* fence, bool* complete);
int nv_fence_wait(const nv_fence* fence, uint32_t timeout_ms);
void nv_fence_clear(nv_fence* fence);

#endif
