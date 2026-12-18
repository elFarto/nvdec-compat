#ifndef COMPAT_CHANNEL_H
#define COMPAT_CHANNEL_H
#include "../rm_profile.h"
#include <errno.h>
#include <nvmisc.h>
#include <class/clca6f.h>
#include <classes/video/clc9b0.h>
#include <classes/host/clc46f.h>

#define PB_INC(subch, method, count) \
    ((NVC46F_DMA_INCR_OPCODE_VALUE << 29) | ((uint32_t)(count) << 16) | \
     ((uint32_t)(subch) << 13) | ((uint32_t)(method) >> 2))
#define SUBCH_HOST 0u
#define SUBCH_NVDEC 2u
#define SUBCH_KEPLER_VIDEO 4u

enum {
    SYS_NONCONTIGUOUS = DRF_DEF(OS02, _FLAGS, _PHYSICALITY, _NONCONTIGUOUS),
    SYS_CACHED = SYS_NONCONTIGUOUS | DRF_DEF(OS02, _FLAGS, _COHERENCY, _CACHED),
    DMA_4KB = DRF_DEF(OS46, _FLAGS, _PAGE_SIZE, _4KB),
    DMA_COHERENT = DRF_DEF(OS46, _FLAGS, _CACHE_SNOOP, _ENABLE),
    DMA_DEFER_TLB = DRF_DEF(OS46, _FLAGS, _DEFER_TLB_INVALIDATION, _TRUE),
    PB_SLOT_BYTES = 0x200,
    PB_PICTURE_BYTES = PB_SLOT_BYTES - 6 * sizeof(uint32_t), /* completion semaphore */
};

/* VP8 and AV1 use the same bindings on C7B0 and CFB0, but C7B0
 * takes one 256-byte-unit word per address and CFB0 takes two. */
struct nvdec_method {
    uint32_t method;
    uint64_t value;
    enum { NVDEC_WORD, NVDEC_ADDRESS, NVDEC_SKIP } type;
};

static inline int nvdec_encode(const struct nvdec_config *video, uint32_t *words,
                               size_t capacity, const struct nvdec_method *methods, size_t count)
{
    size_t used = 0;
    for (size_t i = 0; i < count; ++i) {
        const struct nvdec_method *m = &methods[i];
        if (m->type == NVDEC_SKIP)
            continue;
        bool address = m->type == NVDEC_ADDRESS;
        bool wide = address && video->wide_addresses;
        if (capacity - used < (wide ? 3u : 2u))
            return -ENOSPC;
        if (address && (m->value & 255))
            return -EINVAL;
        uint64_t data = address ? m->value >> 8 : m->value;
        if (!wide && data > UINT32_MAX)
            return -EOVERFLOW;
        words[used++] = wide ?
            (NVC46F_DMA_NONINCR_OPCODE_VALUE << 29) | (2u << 16) |
            (SUBCH_NVDEC << 13) | (m->method >> 2) :
            PB_INC(SUBCH_NVDEC, m->method, 1);
        words[used++] = (uint32_t)data;
        if (wide)
            words[used++] = data >> 32;
    }
    return (int)used;
}

struct channel {
    const struct rm_device *rm;
    const struct rm_profile *profile;
    struct nvdec_config video;
    const char *step;
    rm_mapping usermode, userd, pb, fence, errnote;
    uint64_t pb_va, fence_va, err_va;
    uint32_t token, put;
};

int channel_open(struct channel *c, const struct rm_device *rm, const struct rm_profile *profile);
int channel_open_vp(struct channel *c, const struct channel *decoder);
int channel_open_copy(struct channel *c, const struct channel *decoder);
int channel_detile(struct channel *c, uint64_t src, uint64_t dst, unsigned pitch,
                   unsigned rows, uint32_t serial);
void channel_close(struct channel *c);
int channel_submit(struct channel *c, const uint32_t *words, size_t count);
/* Serial suite. Append a decoder release and wait before the next picture. */
int channel_submit_picture(struct channel *c, const uint32_t *words, size_t count,
                           uint32_t value);
int channel_invalidate(const struct channel *c);
int channel_map(const struct channel *c, NvHandle handle, size_t bytes, NvU32 flags, uint64_t *va);
int channel_sysmem(const struct channel *c, NvHandle handle, size_t size, rm_mapping *map);
int channel_surface(const struct channel *c, NvHandle handle, size_t size, rm_mapping *map, uint64_t *va);
#endif
