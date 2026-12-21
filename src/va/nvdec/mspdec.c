#include "mspdec.h"
#include "layout.h"
#include "rm/video_classes.h"

#include <drm_fourcc.h>
#include <errno.h>

#include <class/cl2080.h>

enum { MSPDEC_SUBCHANNEL = 4 };

enum mspdec_stage {
    MSPDEC_PARSED,
    MSPDEC_RECONSTRUCTED,
    MSPDEC_PRESENTED,
};

int mspdec_plan_nv12(const nv_decoder *dec, const nv_picture *pic,
                     const nv_surface_alloc *dst, const nv_surface_alloc *display_dst,
                     nv_decode_plan *out)
{
    if (display_dst) {
        return -ENOTSUP;
    }
    const nv_layout *layout = &dst->layout;
    if (dec->dev->profile.presentation_class != GF100_MSPPP ||
        !nv_decode_nv12_layout(pic, dst) || dst->image_kind != NV_IMAGE_LINEAR ||
        (dst->memory_flags & RM_MEMORY_BLOCK_LINEAR) || layout->modifier != DRM_FORMAT_MOD_LINEAR ||
        layout->planes[0].pitch / 16 > 255 || (layout->planes[1].offset & 255)) {
        return -ENOTSUP;
    }

    /* Each plane contains two independently aligned fields of 16x16 tiles.
     * MSPPP uses the same pitch, but its UV plane can start further down. */
    nv_surface_alloc fields = nv_decode_private_image(layout, NV_IMAGE_MSPDEC_FIELDS);
    fields.layout.width = pic->coded.width;
    fields.layout.height = pic->coded.height;
    nv_plane *y = &fields.layout.planes[0], *uv = &fields.layout.planes[1];
    y->padded_rows = (pic->coded.height + 31u) & ~31u;
    uv->padded_rows = ((pic->coded.height + 63u) / 64u) * 32u;
    if (y->padded_rows > layout->planes[0].padded_rows ||
        uv->padded_rows > layout->planes[1].padded_rows) {
        return -ENOTSUP;
    }
    uv->offset = (uint64_t)y->pitch * y->padded_rows;
    fields.layout.image_size = uv->offset + (uint64_t)uv->pitch * uv->padded_rows;
    *out = (nv_decode_plan){ .reconstruction = fields, .output = NV_OUTPUT_MSPPP };
    return 0;
}

static int mspdec_open_engine(nv_channel **channel, rm_device *dev, uint32_t type,
                              uint32_t cls)
{
    nv_channel_desc desc = { .engine_type = type };
    int rc = channel_create(channel, dev, &desc);
    if (rc) {
        return rc;
    }
    return channel_set_engine(*channel, MSPDEC_SUBCHANNEL, cls, NULL, 0, NULL);
}

int mspdec_open(nv_decoder *dec)
{
    rm_device *dev = dec->dev;
    int rc = mspdec_open_engine(&dec->channel, dev, dev->profile.engine, dev->profile.decoder);
    if (!rc) {
        rc = mspdec_open_engine(&dec->reconstruct, dev, NV2080_ENGINE_TYPE_VP,
                                dev->profile.reconstruction_class);
    }
    if (!rc) {
        rc = mspdec_open_engine(&dec->present, dev, NV2080_ENGINE_TYPE_PPP,
                                dev->profile.presentation_class);
    }
    if (!rc) {
        rc = rm_semaphore_create(&dec->done, dev, MSPDEC_PRESENTED + 1);
    }
    return rc;
}

static int mspdec_execute(nv_decoder *dec, nv_channel *channel, enum mspdec_stage stage,
                          const mspdec_method *commands, size_t count)
{
    uint32_t words[48];
    nv_cmd_writer writer;
    channel_writer_init(&writer, words, sizeof words / sizeof *words);
    /* The host FIFO waits for the previous engine before dispatching
     * video commands. Only the final release needs a CPU wait. */
    if (stage != MSPDEC_PARSED) {
        uint64_t address;
        int rc = rm_semaphore_address(dec->done, stage - 1, &address);
        if (!rc) {
            rc = channel_encode_semaphore(channel, &writer, 0, channel->ops->host_semaphore,
                                          NV_SEM_ACQUIRE, address, dec->sequence);
        }
        if (rc) {
            return rc;
        }
    }
    for (size_t i = 0; i < count; ++i) {
        int rc = channel_write_packet(&writer, MSPDEC_SUBCHANNEL, commands[i].offset,
                                      &commands[i].value, 1);
        if (rc) {
            return rc;
        }
    }
    return channel_submit_with_release(channel, words, writer.count, MSPDEC_SUBCHANNEL,
                                        NV_SEM_METHOD_VIDEO_EXECUTE, dec->done,
                                        stage, dec->sequence);
}

int mspdec_submit(nv_decoder *dec,
                  const mspdec_method *parse, size_t parse_count,
                  const mspdec_method *reconstruct, size_t reconstruct_count,
                  const mspdec_method *present, size_t present_count)
{
    int rc = mspdec_execute(dec, dec->channel, MSPDEC_PARSED, parse, parse_count);
    if (!rc) {
        rc = mspdec_execute(dec, dec->reconstruct, MSPDEC_RECONSTRUCTED,
                            reconstruct, reconstruct_count);
    }
    if (!rc) {
        rc = mspdec_execute(dec, dec->present, MSPDEC_PRESENTED, present, present_count);
    }
    if (!rc) {
        rc = rm_semaphore_wait(dec->done, MSPDEC_PRESENTED, dec->sequence, 2000);
    }
    if (rc) {
        /* A partially queued job may still own the picture's surfaces. */
        nv_decoder_close(dec);
        dec->failed = true;
    }
    return rc;
}
