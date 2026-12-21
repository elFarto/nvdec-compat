#include "h264_mspdec.h"
#include "h264.h"
#include "layout.h"
#include "mspdec.h"
#include "../../common/msvld_h264.h"
#include "../../common/msvld_stream.h"

#include <classes/video/clc9b0.h>
#include <errno.h>
#include <string.h>

enum { UNIT = 256, H264_CODEC = 3 };

struct h264_input {
    uint8_t comm[4096];
    _Alignas(UNIT) struct h264_vp vp;
    _Alignas(UNIT) uint8_t status[UNIT];
    _Alignas(UNIT) struct h264_bsp header;
    _Alignas(UNIT) msvld_stream params;
    _Alignas(128) uint32_t slices[];
};

static int h264_mspdec_open(nv_decoder *dec)
{
    int rc = h264_open(dec);
    return rc ? rc : mspdec_open(dec);
}

static int h264_mspdec_decode(nv_decoder *dec, const nv_picture *picture,
                              const nv_bindings *bindings)
{
    static const uint8_t eos[] = { 0, 0, 1, 0x0b, 0, 0, 0, 0, 0, 0, 1, 0x0b, 0, 0, 0, 0 };
    const nv_picture_h264 *pic = (const nv_picture_h264 *)picture;
    const nv_bitstream *stream = &picture->stream;
    nvdec_h264_pic_s p = pic->setup;
    unsigned width = p.PicWidthInMbs, height = p.FrameHeightInMbs;
    if (!width || !height || width > 255 || height > 255 || !stream->count ||
        stream->count > width * height || stream->size > UINT32_MAX) {
        return -EINVAL;
    }
    uint64_t bases[H264_SLOTS];
    h264_state next = {0};
    int rc = h264_bind_slots(dec->private_data, pic, bindings, &p, bases, &next);
    if (rc) {
        return rc;
    }
    /* Keep motion slots in VRAM across input buffer growth. */
    unsigned slots = pic->max_refs + 1;
    h264_workspace w = h264_get_workspace(width, height, slots);
    uint64_t motion = w.coloc_stride * slots;
    uint32_t ring_bytes = msvld_h264_ring_bytes(width, height);
    uint32_t table_bytes = (stream->count + 1) * sizeof *stream->offsets;
    uint32_t inter = (offsetof(struct h264_input, slices) + table_bytes + UNIT - 1) & ~(UNIT - 1);
    uint32_t inter_bytes = stream->count * H264_INTER_BYTES_PER_SLICE;
    uint32_t bucket = inter + inter_bytes;
    uint32_t ring = bucket + w.coloc_offset;
    uint32_t input = ring + ring_bytes;
    if ((picture->refs[0] || picture->part == NV_SECOND_FIELD) && dec->aux.region.size < motion) {
        return -EINVAL;
    }
    rc = nv_decoder_reserve_aux(dec, motion);
    if (!rc) {
        rc = nv_decoder_reserve(dec, input + (uint64_t)stream->size);
    }
    if (rc) {
        return rc;
    }

    struct h264_input *data = dec->cpu.ptr;
    memset(data, 0, bucket);
    data->header = msvld_h264_header(&p);
    /* Replace the VA adapter's zero padding with two padded EOS NALs. */
    data->params = msvld_contiguous_stream(stream->size);
    memcpy(data->slices, stream->offsets, table_bytes);
    uint8_t *packet = (uint8_t *)data + input;
    uint32_t bytes = stream->offsets[stream->count];
    if (bytes + sizeof eos != stream->size) {
        return -EINVAL;
    }
    memcpy(packet, stream->data, bytes);
    memcpy(packet + bytes, eos, sizeof eos);

    const nv_plane *y = &bindings->target.layout->planes[0];
    const nv_plane *uv = &bindings->target.layout->planes[1];
    data->vp = (struct h264_vp){
        .width_mb = width, .height_mb = height,
        .y_pitch = y->pitch, .uv_pitch = uv->pitch,
        .y_bottom = uv->offset / (2 * UNIT), .uv_top = uv->offset / UNIT,
        .uv_bottom = (uv->offset + uv->pitch * uv->padded_rows / 2) / UNIT,
        .uv_frame = uv->offset / UNIT,
        .coloc_stride = w.coloc_stride / UNIT,
        .bucket_size = w.history_units, .ring_size = ring_bytes / UNIT,
    };
    memcpy(data->vp.packed, (const uint8_t *)&p + VP_FLAGS, sizeof data->vp.packed);
    const mspdec_job job = {
        .application = NVC9B0_SET_APPLICATION_ID_ID_H264, .codec = H264_CODEC,
        .parse_control = mspdec_parse_control(H264_CODEC, stream->count),
        .setup = offsetof(struct h264_input, header),
        .params = offsetof(struct h264_input, params),
        .stream = input, .ring = ring, .ring_bytes = ring_bytes,
        .comm = offsetof(struct h264_input, comm),
        .vp = offsetof(struct h264_input, vp),
        .inter = inter, .inter_bytes = inter_bytes,
        .status = offsetof(struct h264_input, status),
        .bucket = bucket, .parse_bucket_bytes = w.mbhist_bytes,
        .temp = dec->aux.va, .slots = bases, .slices = stream->count,
    };
    rc = mspdec_submit(dec, bindings, &job);
    if (!rc) {
        h264_commit(dec, &p, &next);
    }
    return rc;
}

const nv_decoder_ops nv_h264_mspdec_ops = {
    .name = "h264_mspdec",
    .codec = NV_DECODE_CODEC_H264,
    .probe = mspdec_probe,
    .open = h264_mspdec_open,
    .plan = mspdec_plan_nv12,
    .reference_compatible = nv_decode_matching_reference,
    .decode = h264_mspdec_decode,
    .close = h264_close,
};
