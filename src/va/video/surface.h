#ifndef NV_VIDEO_SURFACE_H
#define NV_VIDEO_SURFACE_H

#include <pthread.h>
#include <stdbool.h>
#include <stdatomic.h>
#include <stdint.h>

#include "rm/device.h"
#include "rm/memory.h"
#include "drm/layout.h"

typedef struct nv_surface_desc {
    uint32_t width;
    uint32_t height;
    uint32_t fourcc;
    uint32_t usage;          /* enum nv_surface_usage bitmask */
    bool modifier_requested;
    uint64_t modifier;
} nv_surface_desc;

enum nv_image_kind {
    NV_IMAGE_LINEAR,
    NV_IMAGE_BLOCK_LINEAR,
    NV_IMAGE_MSPDEC_FIELDS,
};

typedef struct nv_surface_alloc {
    enum nv_image_kind image_kind;
    nv_layout layout;
    uint64_t alignment;
    enum rm_memory_kind kind;
    uint32_t memory_flags;   /* RM_MEMORY_* flags */
    bool exportable;
    bool cpu_map;
} nv_surface_alloc;

typedef struct nv_surface_storage {
    rm_region region;        /* one contiguous allocation */
    rm_gpu_mapping gpu;
    rm_cpu_mapping cpu;      /* valid only when requested */
    nv_surface_alloc spec;   /* immutable after allocation */
    atomic_uint refs;
    int prime_fd;            /* cached export, protected by the surface lock */
} nv_surface_storage;

typedef struct nv_surface {
    rm_device *dev;
    uint32_t width;
    uint32_t height;
    uint32_t fourcc;
    uint32_t usage;
    bool modifier_requested;
    uint64_t modifier;       /* client constraint, valid only if requested */
    /* Each occupied slot owns one reference, even when aliased. */
    nv_surface_storage *decode;
    nv_surface_storage *presentation;
    uint64_t generation;
    uint32_t writer_id;
    uint32_t coded_width, coded_height; /* last reconstruction */
    bool decode_failed;
    atomic_uint refs;
    pthread_mutex_t lock;
} nv_surface;

int surface_create(rm_device *dev, const nv_surface_desc *desc,
                   nv_surface **out);
void surface_storage_ref(nv_surface_storage *storage);
void surface_storage_unref(nv_surface_storage *storage);

/* Paired reconstruction uses the presentation pitch and allocation capacity. */
nv_surface_alloc surface_private_nv12(const nv_layout *presentation,
                                      enum nv_image_kind kind, uint32_t coded_height);

/* Caller holds surface->lock. Compatible roles share a single mapping. */
int surface_ensure_decode_locked(nv_surface *surface, const nv_surface_alloc *req);
int surface_ensure_presentation_locked(nv_surface *surface, const nv_surface_alloc *req);
void surface_ref(nv_surface *surface);
void surface_unref(nv_surface *surface);

#endif
