#include "decoder.h"

#include <errno.h>
#include <classes/video/clc9b0.h>
#include <class/cl2080.h>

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

void nv_decoder_close(nv_decoder *dec)
{
    if (dec->channel) {
        channel_destroy(dec->channel);
    }
    if (dec->done) {
        rm_semaphore_destroy(dec->done);
    }
    release_input(dec);
    *dec = (nv_decoder){0};
}

int nv_decoder_method(nv_cmd_writer *writer, uint32_t method, uint32_t value)
{
    return channel_write_packet(writer, NVDEC_SUBCHANNEL, method, &value, 1);
}

int nv_decoder_open(nv_decoder *dec, rm_device *dev, uint32_t application)
{
    dec->dev = dev;
    int rc = channel_create(&dec->channel, dev, &(nv_channel_desc){0});
    if (rc) {
        return rc;
    }
    rc = rm_semaphore_create(&dec->done, dev, 1);
    if (rc) {
        return rc;
    }
    NV_NVDEC_ALLOCATION_PARAMETERS params = {
        .size = sizeof params,
        .engineInstance = NV2080_ENGINE_TYPE_NVDEC_IDX(dev->profile.engine),
    };
    rc = channel_set_engine(dec->channel, NVDEC_SUBCHANNEL, dev->profile.decoder,
                            &params, sizeof params, NULL);
    if (rc) {
        return rc;
    }

    uint32_t words[4];
    nv_cmd_writer writer;
    channel_writer_init(&writer, words, 4);
    rc = nv_decoder_method(&writer, NVC9B0_SET_APPLICATION_ID, application);
    if (!rc) {
        rc = nv_decoder_method(&writer, NVC9B0_SET_WATCHDOG_TIMER, 0x0fffffff);
    }
    return rc ? rc : channel_submit(dec->channel, words, writer.count);
}

int nv_decoder_reserve(nv_decoder *dec, uint64_t bytes)
{
    if (dec->gpu.region.size >= bytes) {
        return 0;
    }
    /* One synchronous job, so the old input is idle here. */
    release_input(dec);
    bytes = (bytes + 0xffff) & ~0xffffull;
    int rc = rm_memory_alloc(dec->dev, RM_MEMORY_SYSTEM, bytes, 0,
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

int nv_decoder_submit(nv_decoder *dec, const nv_cmd_writer *writer)
{
    uint32_t value = ++dec->sequence;
    int rc = channel_submit_with_release(dec->channel, writer->words,
                                         writer->count, NVDEC_SUBCHANNEL,
                                         NV_SEM_METHOD_VIDEO, dec->done, 0, value);
    if (rc) {
        return rc;
    }
    rc = rm_semaphore_wait(dec->done, 0, value, 2000);
    if (rc) {
        /* Stop the channel before the caller drops any surface pins. */
        dec->failed = true;
        channel_destroy(dec->channel);
        dec->channel = NULL;
    }
    return rc;
}
