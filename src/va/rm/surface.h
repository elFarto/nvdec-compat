#ifndef NV_RM_SURFACE_H
#define NV_RM_SURFACE_H

#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>

#include "device.h"
#include "memory.h"
#include "../drm/layout.h"

typedef struct nv_surface_desc {
    uint32_t width;
    uint32_t height;
    uint32_t fourcc;
    uint32_t usage;          /* enum nv_surface_usage bitmask */
    bool modifier_requested;
    uint64_t modifier;
} nv_surface_desc;

typedef struct nv_surface_alloc {
    uint64_t size;
    uint64_t alignment;
    enum rm_memory_kind kind;
    uint32_t memory_flags;   /* RM_MEMORY_* flags */
    uint64_t modifier;
    bool exportable;
    bool cpu_map;
} nv_surface_alloc;

typedef struct nv_surface_storage {
    rm_region region;        /* one contiguous allocation */
    rm_gpu_mapping gpu;
    rm_cpu_mapping cpu;      /* valid only when requested */
    uint64_t modifier;
    int prime_fd;            /* cached export, protected by the surface lock */
    bool owned;              /* false when backed by an imported region */
} nv_surface_storage;

typedef struct nv_surface {
    rm_device *dev;
    uint32_t width;
    uint32_t height;
    uint32_t fourcc;
    uint32_t usage;
    bool modifier_requested;
    uint64_t modifier;       /* client constraint, valid only if requested */
    bool exportable;         /* true when decode storage is export-ready */
    nv_surface_storage *decode;
    nv_surface_storage *presentation;
    rm_region aux;           /* decoder-attached auxiliary storage */
    uint64_t generation;
    uint32_t writer_id;
    uint32_t coded_width, coded_height; /* last reconstruction */
    bool decode_failed;
    uint32_t refs;
    pthread_mutex_t lock;
} nv_surface;

int surface_create(rm_device *dev, const nv_surface_desc *desc,
                   nv_surface **out);
int surface_ensure_decode(nv_surface *surface,
                          const nv_surface_alloc *req,
                          const rm_region **region,
                          uint64_t *gpu_va);
int surface_ensure_presentation(nv_surface *surface,
                                const nv_surface_alloc *req,
                                const rm_region **region,
                                uint64_t *gpu_va);
void surface_ref(nv_surface *surface);
void surface_unref(nv_surface *surface);
void surface_destroy(nv_surface *surface);

#endif
