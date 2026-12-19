#include "mpeg2_kepler.h"

#include <errno.h>
#include <string.h>

#include <class/cl2080.h>
#include <classes/video/clc9b0.h>
#include "rm/video_classes.h"

/* Shared MSVLD/MSPDEC workspace from the GK104 fixture traces. */
enum {
    VIDEO = 4,
    PARSED = 0, RECONSTRUCTED = 1, PRESENTED = 2,
    K_SETUP = 0, K_STREAM_PARAMS = 0x100, K_SLICES = 0x180, K_VP_SETUP = 0x2000,
    K_INTER_PARAMS = 0x2300, K_VP_STATUS = 0x22300,
    K_COMM = 0x30000, K_TEMP = 0x50000, K_BUCKET = 0x251100,
    K_RING = 0x270000, K_STREAM = 0x370000, K_STREAM_BYTES = 0x400000,
    MSPPP_APPLICATION = 3, MSPPP_LINEAR = 0x1000, MSPPP_CAPS = 0x10,
    RING_BYTES = 0xe1200,
    MSVLD_MPEG2_CONTROL = 0xb0001, MSPDEC_MPEG2_CONTROL = 0x01001011,
};

/* Split firmware ABI, matching the R470 setup at method 0x710. */
struct mpeg2_vp {
    uint16_t width_mb, height_mb;
    uint32_t pitch_y, pitch_uv;
    uint32_t y_top, y_bottom, y_frame, uv_top, uv_bottom, uv_frame;
    uint32_t bucket_size, ring_size;
    uint16_t layout, alternate_scan, second_field, structure, reserved[3], intra;
    uint32_t f_code[4], type, precision, q_scale, top_first, full_fwd, full_bwd;
    uint8_t intra_matrix[64], nonintra_matrix[64];
};
_Static_assert(sizeof(struct mpeg2_vp) == 0xe4, "MSPDEC MPEG-2 picture");

static int open_engine(nv_channel **channel, rm_device *dev, uint32_t type,
                       uint32_t cls)
{
    nv_channel_desc desc = { .engine_type = type };
    int rc = channel_create(channel, dev, &desc);
    if (rc) {
        return rc;
    }
    return channel_set_engine(*channel, VIDEO, cls, NULL, 0, NULL);
}

int nv_mpeg2_kepler_open(nv_decoder *dec, rm_device *dev)
{
    dec->dev = dev;
    int rc = open_engine(&dec->channel, dev, dev->profile.engine, dev->profile.decoder);
    if (!rc) {
        rc = open_engine(&dec->reconstruct, dev, NV2080_ENGINE_TYPE_VP,
                         dev->profile.reconstruction_class);
    }
    if (!rc) {
        rc = open_engine(&dec->present, dev, NV2080_ENGINE_TYPE_PPP, GF100_MSPPP);
    }
    if (!rc) {
        rc = rm_semaphore_create(&dec->done, dev, PRESENTED + 1);
    }
    if (!rc) {
        rc = nv_decoder_reserve(dec, K_STREAM + K_STREAM_BYTES);
    }
    if (rc) {
        return rc;
    }
    if ((dec->gpu.va & 255) || (dec->gpu.va + K_STREAM + K_STREAM_BYTES - 1) >> 40) {
        return -EOVERFLOW;
    }
    memset(dec->cpu.ptr, 0, K_STREAM + K_STREAM_BYTES);
    return 0;
}

typedef struct method {
    uint32_t offset, value;
} method;

static int execute(nv_decoder *dec, nv_channel *channel, unsigned stage,
                   const method *commands, size_t count)
{
    uint32_t words[48];
    nv_cmd_writer writer;
    channel_writer_init(&writer, words, sizeof words / sizeof *words);
    /* The host FIFO waits for the previous engine before dispatching
     * video commands. Only the final release needs a CPU wait. */
    if (stage != PARSED) {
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
        int rc = channel_write_packet(&writer, VIDEO, commands[i].offset,
                                      &commands[i].value, 1);
        if (rc) {
            return rc;
        }
    }
    return channel_submit_with_release(channel, words, writer.count, VIDEO,
                                        NV_SEM_METHOD_VIDEO_EXECUTE, dec->done,
                                        stage, dec->sequence);
}

int nv_mpeg2_kepler_decode(nv_decoder *dec, const nv_picture_mpeg2 *pic,
                           const nv_layout *layout)
{
    const nv_bitstream *stream = &pic->base.stream;
    const nv_surface *target = pic->base.target;
    uint64_t dest = target->decode->gpu.va;
    uint64_t forward = pic->forward ? pic->forward->decode->gpu.va : dest;
    uint64_t backward = pic->backward ? pic->backward->decode->gpu.va : forward;
    uint64_t output = target->presentation->gpu.va;
    uint64_t addresses = dest | forward | backward | output;
    if ((addresses >> 40) || (addresses & 255) ||
        (output + layout->allocation_size - 1) >> 40) {
        return -EOVERFLOW;
    }
    if (!stream->count || stream->size > K_STREAM_BYTES ||
        stream->count >= (K_VP_SETUP - K_SLICES) / sizeof *stream->offsets ||
        layout->planes[0].pitch / 16 > 255) {
        return -E2BIG;
    }
    uint8_t *mem = dec->cpu.ptr;
    memset(mem, 0, K_INTER_PARAMS);
    memset(mem + K_VP_STATUS, 0, 0x100);
    memcpy(mem + K_STREAM, stream->data, stream->size);
    memcpy(mem + K_SLICES, stream->offsets, (stream->count + 1) * sizeof *stream->offsets);
    uint32_t bytes = stream->offsets[stream->count];
    const struct {
        uint32_t reserved, slice_bytes, reserved2, eos_bytes;
        uint32_t capacity, start, end, limit;
    } params = {
        .slice_bytes = bytes, .eos_bytes = stream->size - bytes,
        .capacity = K_STREAM_BYTES, .end = bytes & ~3u, .limit = K_STREAM_BYTES,
    };
    memcpy(mem + K_STREAM_PARAMS, &params, sizeof params);

    nvdec_mpeg2_pic_s header = pic->setup;
    uint32_t width = (dec->coded.width + 15) / 16;
    uint32_t height = (dec->coded.height + 15) / 16;
    uint32_t stride = layout->planes[0].pitch / 16;
    /* One field tile covers 16 bytes by 16 lines, in 256-byte address units. */
    uint32_t y_field = stride * ((height + 1) / 2);
    uint32_t uv_field = stride * ((height + 3) / 4);
    header.FrameHeight = height * 16;
    header.tileFormat = 0;
    enum { start = offsetof(nvdec_mpeg2_pic_s, FrameWidth) };
    _Static_assert(offsetof(nvdec_mpeg2_pic_s, f_code) == start + 12, "MSVLD header");
    memcpy(mem + K_SETUP, (const uint8_t *)&header + start, 16);
    const nvdec_mpeg2_pic_s *p = &pic->setup;
    struct mpeg2_vp vp = {
        .width_mb = width, .height_mb = height,
        .pitch_y = stride * 16, .pitch_uv = stride * 16,
        .y_bottom = y_field, .uv_top = 2 * y_field,
        .uv_bottom = 2 * y_field + uv_field, .uv_frame = 2 * y_field,
        .bucket_size = 3 * width, .ring_size = RING_BYTES >> 8,
        .alternate_scan = p->alternate_scan, .structure = p->picture_structure,
        .intra = p->picture_coding_type == 1, .type = p->picture_coding_type,
        .precision = p->intra_dc_precision, .q_scale = p->q_scale_type,
        .top_first = p->top_field_first,
    };
    for (unsigned i = 0; i < 4; ++i) {
        vp.f_code[i] = p->f_code[i];
    }
    memcpy(vp.intra_matrix, p->quant_mat_8x8intra, 64);
    memcpy(vp.nonintra_matrix, p->quant_mat_8x8nonintra, 64);
    memcpy(mem + K_VP_SETUP, &vp, sizeof vp);

    uint32_t index = dec->sequence++;
    const rm_channel_ops *ops = dec->channel->ops;
#define ADDR(offset) ((dec->gpu.va + (offset)) >> 8)
    const method parse[] = {
        { NVC9B0_SET_WATCHDOG_TIMER, ops->decoder_watchdog },
        { NVC9B0_SET_APPLICATION_ID, NVC9B0_SET_APPLICATION_ID_ID_MPEG12 },
        { 0x700, MSVLD_MPEG2_CONTROL | (stream->count << 4) },
        { 0x704, ADDR(K_STREAM_PARAMS) }, { 0x708, ADDR(K_STREAM) },
        { 0x70c, ADDR(K_COMM) }, { 0x710, index },
        { 0x600, ADDR(K_SETUP) }, { 0x604, ADDR(K_INTER_PARAMS) },
        { 0x608, ADDR(K_RING) }, { 0x60c, RING_BYTES },
    };
    const method reconstruct[] = {
        { NVC9B0_SET_WATCHDOG_TIMER, ops->reconstruction_watchdog },
        { NVC9B0_SET_APPLICATION_ID, NVC9B0_SET_APPLICATION_ID_ID_MPEG12 },
        { 0x700, MSPDEC_MPEG2_CONTROL }, { 0x704, index },
        { 0x710, ADDR(K_VP_SETUP) }, { 0x714, ADDR(K_INTER_PARAMS) },
        { 0x718, ADDR(K_RING) }, { 0x71c, ADDR(K_TEMP) },
        { 0x720, ADDR(K_BUCKET) }, { 0x724, ADDR(K_COMM) },
        { 0x72c, dest >> 8 }, { 0x730, forward >> 8 }, { 0x734, backward >> 8 },
        { 0x708, ADDR(K_VP_STATUS) },
    };
#undef ADDR

    /* MSPPP weaves the fields directly into the exported planes. Its
     * width must cover the padded pitch, even when MSPDEC decodes fewer
     * macroblocks. See docs/msppp.md. */
    uint32_t y = output >> 8, uv = (output + layout->planes[1].offset) >> 8;
    uint32_t in = dest >> 8;
    const method present[] = {
        { NVC9B0_SET_APPLICATION_ID, MSPPP_APPLICATION },
        { NVC9B0_SET_WATCHDOG_TIMER, ops->reconstruction_watchdog },
        { 0x700, (stride << 24) | (stride << 16) | MSPPP_LINEAR },
        { 0x704, (stride << 24) | (stride << 16) | (height << 8) | stride },
        { 0x708, in }, { 0x70c, in + y_field },
        { 0x710, in + vp.uv_top }, { 0x714, in + vp.uv_bottom },
        { 0x718, y }, { 0x71c, y + y_field },
        { 0x720, uv }, { 0x724, uv + uv_field },
        { 0x734, index + 1 }, { 0x738, MSPPP_CAPS },
    };
    int rc = execute(dec, dec->channel, PARSED, parse, sizeof parse / sizeof *parse);
    if (!rc) {
        rc = execute(dec, dec->reconstruct, RECONSTRUCTED, reconstruct,
                     sizeof reconstruct / sizeof *reconstruct);
    }
    if (!rc) {
        rc = execute(dec, dec->present, PRESENTED, present, sizeof present / sizeof *present);
    }
    if (!rc) {
        rc = rm_semaphore_wait(dec->done, PRESENTED, dec->sequence, 2000);
    }
    if (rc) {
        /* A partially queued job may still own the picture's surfaces. */
        nv_decoder_close(dec);
        dec->failed = true;
    }
    return rc;
}
