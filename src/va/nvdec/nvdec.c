#include "nvdec.h"
#include "copy_c1b5.h"

#include <class/cl2080.h>
#include <classes/video/clc9b0.h>

int nvdec_method(nv_cmd_writer *writer, uint32_t method, uint32_t value)
{
    return channel_write_packet(writer, NVDEC_SUBCHANNEL, method, &value, 1);
}

int nvdec_open(nv_decoder *dec, uint32_t application)
{
    rm_device *dev = dec->dev;
    int rc = channel_create(&dec->channel, dev, &(nv_channel_desc){0});
    if (rc) {
        return rc;
    }
    rc = rm_semaphore_create(&dec->done, dev, NVDEC_COPIED + 1);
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
    rc = nvdec_method(&writer, NVC9B0_SET_APPLICATION_ID, application);
    if (!rc) {
        rc = nvdec_method(&writer, NVC9B0_SET_WATCHDOG_TIMER, 0x0fffffff);
    }
    return rc ? rc : channel_submit(dec->channel, words, writer.count);
}

int nvdec_submit(nv_decoder *dec, const nv_cmd_writer *writer,
                 const nv_bindings *bindings)
{
    uint32_t value = dec->sequence + 1;
    uint32_t words[32];
    nv_cmd_writer copy;
    channel_writer_init(&copy, words, sizeof words / sizeof *words);
    if (bindings->output == NV_OUTPUT_COPY) {
        int rc = c1b5_prepare_copy(dec, &copy, bindings, value);
        if (rc) {
            return rc;
        }
    }
    int rc = channel_submit_with_release(dec->channel, writer->words,
                                         writer->count, NVDEC_SUBCHANNEL,
                                         NV_SEM_METHOD_VIDEO, dec->done,
                                         NVDEC_DECODED, value);
    if (rc) {
        return rc;
    }
    dec->sequence = value;
    if (copy.count) {
        rc = channel_submit(dec->present, copy.words, copy.count);
    }
    if (!rc) {
        unsigned slot = copy.count ? NVDEC_COPIED : NVDEC_DECODED;
        rc = rm_semaphore_wait(dec->done, slot, value, 2000);
    }
    if (rc) {
        /* Stop both channels before the caller drops any surface pins. */
        nv_decoder_close(dec);
        dec->failed = true;
    }
    return rc;
}
