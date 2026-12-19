#ifndef NV_VA_SURFACE_H
#define NV_VA_SURFACE_H

#include <pthread.h>
#include <stdint.h>

#include <va/va.h>

#include "rm/device.h"
#include "rm/surface.h"

typedef struct nv_va_surface_slot {
    nv_surface *surface;
    uint32_t generation;
} nv_va_surface_slot;

typedef struct nv_va_surface_pool {
    pthread_mutex_t lock;
    nv_va_surface_slot *slots;
    uint32_t capacity;
    uint32_t live;
} nv_va_surface_pool;

int nv_va_surface_pool_init(nv_va_surface_pool *pool);
void nv_va_surface_pool_fini(nv_va_surface_pool *pool);

VAStatus nv_va_surface_desc_parse(const rm_device *dev, uint32_t format,
                                  uint32_t width, uint32_t height,
                                  const VASurfaceAttrib *attribs,
                                  uint32_t num_attribs,
                                  nv_surface_desc *out);
VAStatus nv_va_surface_pool_create(nv_va_surface_pool *pool, rm_device *dev,
                                   uint32_t format, uint32_t width,
                                   uint32_t height,
                                   const VASurfaceAttrib *attribs,
                                   uint32_t num_attribs, uint32_t count,
                                   VASurfaceID *ids);
VAStatus nv_va_surface_pool_destroy(nv_va_surface_pool *pool,
                                    const VASurfaceID *ids, uint32_t count);
nv_surface *nv_va_surface_pool_get(nv_va_surface_pool *pool,
                                   VASurfaceID id);
uint32_t nv_va_fourcc_from_drm(uint32_t drm_fourcc);

VAStatus nv_va_surface_wait(nv_va_surface_pool *pool, VASurfaceID id,
                            uint64_t timeout_ns, VASurfaceStatus *status);

struct nv_driver;
bool nv_va_linear_nv12(const struct nv_driver *drv, const nv_surface *surface);
bool nv_va_native_nv12(const struct nv_driver *drv, const nv_surface *surface);
int nv_va_ensure_private_nv12(nv_surface *target, const nv_layout *layout);
int nv_va_ensure_nv12(struct nv_driver *drv, nv_surface *surface,
                      nv_layout *layout, const rm_region **region);

#endif
