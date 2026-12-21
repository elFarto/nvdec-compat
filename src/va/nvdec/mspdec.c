#include "mspdec.h"
#include "layout.h"
#include "rm/video_classes.h"

#include <drm_fourcc.h>
#include <errno.h>
#include <string.h>

#include <class/cl2080.h>
#include <classes/video/clc9b0.h>

enum {
    /* R470 sets these bits independently of picture size and type.
     * The meanings of MSVLD bit 19 and MSPDEC bit 24 are unknown. */
    MSVLD_RESET_COMM = 1u << 16,
    MSVLD_WATCHDOG = 1u << 17,
    MSVLD_UNKNOWN_19 = 1u << 19,
    MSPDEC_IRQ_RECORD = 1u << 4,
    MSPDEC_WATCHDOG = 1u << 12,
    MSPDEC_UNKNOWN_24 = 1u << 24,
    MSPPP_APPLICATION = 3, MSPPP_LINEAR = 1u << 12, MSPPP_CAPS = 1u << 4,
};

bool mspdec_probe(const rm_profile *profile, bool cross_gpu)
{
    (void)cross_gpu;
    return nv_layout_supports_fourcc(&profile->layout, DRM_FORMAT_NV12) &&
           profile->decoder == GK104_MSVLD &&
           profile->reconstruction_class == GK104_MSPDEC &&
           profile->presentation_class == GF100_MSPPP;
}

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
    /* The longest job binds all 17 H.264 pictures after a FIFO wait. */
    uint32_t words[64];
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

static int mspdec_run(nv_decoder *dec,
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

uint32_t mspdec_ring_bytes(uint32_t width, uint32_t height)
{
    /* libnvcuvid 470.256.02, 0x1cb73 and 0x1da3c. The two fields
     * need equally many rows, but the row overhead uses the coded height.
     * MSVLD finishes before MSPDEC drains the ring, so size for a full
     * picture regardless of how small the compressed stream is. */
    enum { bytes_per_mb = 948, bytes_per_row = 520, min_ring = 64 * 1024 };
    uint32_t macroblocks = width * ((height + 1) & ~1u);
    uint32_t ring = bytes_per_mb * macroblocks + bytes_per_row * height;
    return ring < min_ring ? min_ring : (ring + 255) & ~255u;
}

uint32_t mspdec_parse_control(uint32_t codec, uint32_t count)
{
    /* R470 0x1f3c1..0x1f3e3 skips control bits 16 through 19. */
    uint32_t slices = ((count & 0xfff) << 4) | ((count >> 12) << 20);
    return codec | slices | MSVLD_RESET_COMM | MSVLD_WATCHDOG | MSVLD_UNKNOWN_19;
}

int mspdec_submit(nv_decoder *dec, const nv_bindings *bindings, const mspdec_job *job)
{
    const nv_layout *layout = bindings->target.layout;
    const nv_layout *dst = bindings->presentation.layout;
    if (!dst || layout->planes[0].pitch != dst->planes[0].pitch ||
        dst->planes[1].pitch != dst->planes[0].pitch) {
        return -EINVAL;
    }
    uint64_t dest = bindings->target.va, output = bindings->presentation.va;
    uint64_t addresses = dest | job->forward | job->backward | output | job->temp | dec->gpu.va;
    if ((addresses >> 40) || (addresses & 255) ||
        (output + dst->allocation_size - 1) >> 40 ||
        (dec->gpu.va + dec->gpu.region.size - 1) >> 40) {
        return -EOVERFLOW;
    }
    const nv_plane *luma = &layout->planes[0], *chroma = &layout->planes[1];
    uint32_t stride = luma->pitch / 16;
    uint32_t y_field = chroma->offset / 512;
    uint32_t uv_field = chroma->pitch * chroma->padded_rows / 512;
    uint32_t height_mb = (layout->height + 15) / 16;
    uint32_t index = dec->sequence;
    const rm_channel_ops *ops = dec->channel->ops;
#define ADDR(offset) ((dec->gpu.va + (offset)) >> 8)
    const uint32_t vp_control = job->codec | MSPDEC_IRQ_RECORD |
        MSPDEC_WATCHDOG | MSPDEC_UNKNOWN_24;
    bool vc1 = job->application == NVC9B0_SET_APPLICATION_ID_ID_VC1;
    bool h264 = job->application == NVC9B0_SET_APPLICATION_ID_ID_H264;
    const mspdec_method parse[] = {
        { NVC9B0_SET_WATCHDOG_TIMER, ops->decoder_watchdog },
        { NVC9B0_SET_APPLICATION_ID, job->application },
        { MSVLD_CONTROL, job->parse_control },
        { MSVLD_STREAM_PARAMS, ADDR(job->params) },
        { MSVLD_STREAM, ADDR(job->stream) },
        { MSVLD_COMM, ADDR(job->comm) },
        { MSVLD_INDEX, index },
    };
    const mspdec_method h264_parse[] = {
        { MSVLD_H264_SETUP, ADDR(job->setup) },
        { MSVLD_H264_INTER, ADDR(job->inter) },
        { MSVLD_H264_INTER_BYTES, job->inter_bytes },
        { MSVLD_H264_RING, ADDR(job->ring) },
        { MSVLD_H264_RING_BYTES, job->ring_bytes },
        { MSVLD_H264_MBHIST, ADDR(job->bucket) },
        { MSVLD_H264_MBHIST_BYTES, job->parse_bucket_bytes },
    };
    const mspdec_method mpeg2_vc1_parse[] = {
        { vc1 ? MSVLD_VC1_SETUP : MSVLD_MPEG2_SETUP, ADDR(job->setup) },
        { vc1 ? MSVLD_VC1_INTER : MSVLD_MPEG2_INTER, ADDR(job->inter) },
        { vc1 ? MSVLD_VC1_RING : MSVLD_MPEG2_RING, ADDR(job->ring) },
        { vc1 ? MSVLD_VC1_RING_BYTES : MSVLD_MPEG2_RING_BYTES, job->ring_bytes },
        { MSVLD_VC1_BUCKET, ADDR(job->bucket) },
        { MSVLD_VC1_BUCKET_BYTES, job->parse_bucket_bytes },
    };
    mspdec_method commands[(sizeof parse + sizeof h264_parse) / sizeof *parse];
    size_t parse_count = sizeof parse / sizeof *parse;
    memcpy(commands, parse, sizeof parse);
    size_t extra = h264 ? sizeof h264_parse : sizeof mpeg2_vc1_parse;
    if (!h264 && !vc1) {
        extra -= 2 * sizeof *parse;
    }
    memcpy(commands + parse_count, h264 ? h264_parse : mpeg2_vc1_parse, extra);
    parse_count += extra / sizeof *parse;
    const mspdec_method vp[] = {
        { NVC9B0_SET_WATCHDOG_TIMER, ops->reconstruction_watchdog },
        { NVC9B0_SET_APPLICATION_ID, job->application },
        { MSPDEC_CONTROL, vp_control },
        { MSPDEC_INDEX, index },
        { MSPDEC_SETUP, ADDR(job->vp) },
        { MSPDEC_INTER, ADDR(job->inter) },
        { MSPDEC_RING, ADDR(job->ring) },
        { MSPDEC_TEMP, job->temp >> 8 },
        { MSPDEC_BUCKET, ADDR(job->bucket + job->parse_bucket_bytes) },
        { MSPDEC_COMM, ADDR(job->comm) },
        { MSPDEC_STATUS, ADDR(job->status) },
    };
    size_t reconstruct_count = sizeof vp / sizeof *vp;
    mspdec_method reconstruct[sizeof vp / sizeof *vp + 2 + NV_MAX_REFERENCES];
    memcpy(reconstruct, vp, sizeof vp);
    if (h264) {
        reconstruct[reconstruct_count++] = (mspdec_method){ MSPDEC_H264_SLICES, job->slices };
        for (unsigned i = 0; i <= NV_MAX_REFERENCES; i++) {
            uint64_t va = job->slots[i];
            if ((va >> 40) || (va & 255)) {
                return -EOVERFLOW;
            }
            uint32_t method = i < 3 ? MSPDEC_TARGET + i * 4 : MSPDEC_H264_SLOT3 + (i - 3) * 4;
            reconstruct[reconstruct_count++] = (mspdec_method){ method, va >> 8 };
        }
    } else {
        reconstruct[reconstruct_count++] = (mspdec_method){ MSPDEC_TARGET, dest >> 8 };
        reconstruct[reconstruct_count++] = (mspdec_method){ MSPDEC_FORWARD, job->forward >> 8 };
        reconstruct[reconstruct_count++] = (mspdec_method){ MSPDEC_BACKWARD, job->backward >> 8 };
    }

    /* MSPPP weaves the fields directly into the exported planes. Its
     * width must cover the padded pitch, even when MSPDEC decodes fewer
     * macroblocks. See docs/msppp.md. */
    uint32_t y = output >> 8, uv = (output + dst->planes[1].offset) >> 8;
    uint32_t in = dest >> 8;
    uint32_t pitches = (stride << 24) | (stride << 16);
    /* R470 uses the VC-1 application only for range mapping. Ordinary
     * field weaving shares application 3 with the MPEG-2 path. */
    const mspdec_method present[] = {
        { NVC9B0_SET_APPLICATION_ID, job->range_map ? job->application : MSPPP_APPLICATION },
        { NVC9B0_SET_WATCHDOG_TIMER, ops->reconstruction_watchdog },
        { MSPPP_OUTPUT_LAYOUT, pitches | MSPPP_LINEAR | (job->range_map ? job->codec : 0) },
        { MSPPP_INPUT_LAYOUT, pitches | (height_mb << 8) | stride },
        { MSPPP_IN_Y_TOP, in },
        { MSPPP_IN_Y_BOTTOM, in + y_field },
        { MSPPP_IN_UV_TOP, in + 2 * y_field },
        { MSPPP_IN_UV_BOTTOM, in + 2 * y_field + uv_field },
        { MSPPP_OUT_Y_TOP, y },
        { MSPPP_OUT_Y_BOTTOM, y + y_field },
        { MSPPP_OUT_UV_TOP, uv },
        { MSPPP_OUT_UV_BOTTOM, uv + uv_field },
        { MSPPP_INDEX, index + 1 },
        { MSPPP_FLAGS, MSPPP_CAPS },
        { MSPPP_SETUP, ADDR(job->vp) },
        { MSPPP_VC1_RANGE_MAP, job->range_map },
        { MSPPP_COMM, ADDR(job->comm) },
    };
#undef ADDR
    size_t present_count = sizeof present / sizeof *present - (job->range_map ? 0 : 3);
    ++dec->sequence;
    return mspdec_run(dec, commands, parse_count,
                      reconstruct, reconstruct_count,
                      present, present_count);
}
