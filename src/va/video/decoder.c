#include "decoder.h"

#include "nvdec/mpeg2_mspdec.h"
#include "nvdec/mpeg2_nvdec.h"

const nv_decoder_ops *nv_decoder_select(enum nv_decode_codec codec,
                                        const rm_profile *profile, bool cross_gpu)
{
    static const nv_decoder_ops *const backends[] = {
        &nv_mpeg2_nvdec_ops,
        &nv_mpeg2_mspdec_ops,
    };
    for (size_t i = 0; i < sizeof backends / sizeof *backends; ++i) {
        const nv_decoder_ops *ops = backends[i];
        if (ops->codec == codec && ops->probe(profile, cross_gpu)) {
            return ops;
        }
    }
    return NULL;
}

int nv_decoder_start(nv_decoder *dec)
{
    if (dec->opened) {
        return 0;
    }
    int rc = dec->ops->open(dec);
    if (rc) {
        dec->ops->close(dec);
        return rc;
    }
    dec->opened = true;
    return 0;
}

void nv_decoder_close(nv_decoder *dec)
{
    if (dec->opened) {
        dec->ops->close(dec);
        dec->opened = false;
    }
}

static void release_input(nv_decoder *dec)
{
    if (dec->gpu.va) {
        rm_memory_gpu_unmap(dec->dev, &dec->gpu);
    }
    if (dec->cpu.base) {
        rm_memory_cpu_unmap(dec->memory, &dec->cpu);
    }
    if (dec->memory) {
        rm_memory_unref(dec->memory);
        dec->memory = NULL;
    }
}

void nv_decoder_release(nv_decoder *dec)
{
    if (dec->present) {
        channel_destroy(dec->present);
    }
    if (dec->reconstruct) {
        channel_destroy(dec->reconstruct);
    }
    if (dec->channel) {
        channel_destroy(dec->channel);
    }
    if (dec->done) {
        rm_semaphore_destroy(dec->done);
    }
    release_input(dec);
    *dec = (nv_decoder){
        .ops = dec->ops, .dev = dec->dev, .cross_gpu = dec->cross_gpu,
        .coded = dec->coded,
    };
}

int nv_decoder_reserve(nv_decoder *dec, uint64_t bytes)
{
    if (dec->gpu.region.size >= bytes) {
        return 0;
    }
    /* One synchronous job, so the old input is idle here. */
    release_input(dec);
    bytes = (bytes + 0xffff) & ~0xffffull;
    int rc = rm_memory_alloc(dec->dev, RM_MEMORY_KIND_SYSTEM, bytes, 0,
                             RM_MEMORY_NONCONTIGUOUS | RM_MEMORY_CACHED,
                             &dec->memory);
    if (rc) {
        return rc;
    }
    rc = rm_memory_cpu_map(dec->memory, 0, bytes, &dec->cpu);
    if (rc) {
        return rc;
    }
    rm_region region = { .memory = dec->memory, .size = bytes };
    return rm_memory_gpu_map(dec->dev, region,
                             RM_GPU_MAP_4KB | RM_GPU_MAP_COHERENT |
                             RM_GPU_MAP_DEFER_TLB, &dec->gpu);
}
