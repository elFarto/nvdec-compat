#include "h264_nvdec.h"
#include "layout.h"
#include "nvdec.h"
#include "video/h264.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <classes/video/clc9b0.h>

enum { UNIT = 256, SLOTS = NV_MAX_REFERENCES + 1 };

typedef struct h264_state {
    uint32_t sequence[SLOTS];
    bool valid[SLOTS];
    bool field[SLOTS];
    unsigned field_slot;
    unsigned dpb_position[SLOTS];
} h264_state;

static uint64_t align_unit(uint64_t bytes)
{
    return (bytes + UNIT - 1) & ~(uint64_t)(UNIT - 1);
}

h264_workspace h264_nvdec_workspace(unsigned width, unsigned height, unsigned slots)
{
    /* CUVID 620.85.02 at 0x3aed7 allocates 104 bytes per column for
     * MBHIST and three address units per column for history. NVDEC
     * indexes motion data in 256-byte aligned, even-row picture slots. */
    uint32_t history = 3 * width;
    uint32_t mbhist = align_unit(104 * width);
    uint64_t coloc = history * UNIT + mbhist;
    uint64_t stride = align_unit(64ull * width * ((height + 1) & ~1u));
    return (h264_workspace){
        .history_units = history, .mbhist_bytes = mbhist,
        .coloc_offset = coloc, .bytes = coloc + slots * stride,
    };
}

static int h264_open(nv_decoder *dec)
{
    dec->private_data = calloc(1, sizeof(h264_state));
    if (!dec->private_data) {
        return -ENOMEM;
    }
    return nvdec_open(dec, NVC9B0_SET_APPLICATION_ID_ID_H264);
}

static void h264_close(nv_decoder *dec)
{
    free(dec->private_data);
    nv_decoder_release(dec);
}

static unsigned free_dpb_position(const nvdec_h264_pic_s *p)
{
    unsigned pos = 0;
    while (pos < NV_MAX_REFERENCES && p->dpb[pos].state) {
        ++pos;
    }
    return pos;
}

/* Temporal direct prediction needs a stable DPB position independently
 * of both VA array order and the 17 picture/motion slots. An anchor only
 * joins the 16-entry DPB when the client first uses it as a reference. */
static int bind_slots(const h264_state *state, const nv_picture_h264 *pic,
                      const nv_bindings *bindings, nvdec_h264_pic_s *p,
                      uint64_t *bases, h264_state *next)
{
    unsigned slots = pic->max_refs + 1;
    memset(p->dpb, 0, sizeof p->dpb);
    for (unsigned i = 0; i < slots; ++i) {
        bases[i] = bindings->target.va;
    }
    unsigned indices[NV_MAX_REFERENCES];
    unsigned count = 0;
    for (; count < NV_MAX_REFERENCES && pic->base.refs[count]; ++count) {
        const nv_surface *ref = pic->base.refs[count];
        unsigned slot = 0;
        while (slot < slots &&
               (!state->valid[slot] || state->sequence[slot] != ref->writer_sequence)) {
            ++slot;
        }
        if (slot == slots || next->valid[slot] || !bindings->refs[count].size) {
            return -EINVAL;
        }
        next->valid[slot] = true;
        next->field[slot] = state->field[slot];
        next->sequence[slot] = ref->writer_sequence;
        bases[slot] = bindings->refs[count].va;
        indices[count] = slot;
        unsigned pos = state->dpb_position[slot];
        next->dpb_position[slot] = pos;
        if (pos < NV_MAX_REFERENCES) {
            p->dpb[pos] = pic->setup.dpb[count];
        }
    }
    for (unsigned i = 0; i < count; ++i) {
        unsigned slot = indices[i];
        unsigned pos = next->dpb_position[slot];
        if (pos == NV_MAX_REFERENCES) {
            pos = free_dpb_position(p);
            if (pos == NV_MAX_REFERENCES) {
                return -EINVAL;
            }
            next->dpb_position[slot] = pos;
            p->dpb[pos] = pic->setup.dpb[i];
        }
        p->dpb[pos].is_field |= state->field[slot];
        p->dpb[pos].index = slot;
        p->dpb[pos].col_idx = slot;
    }
    /* A complementary pair shares the target slot even when the first
     * field is absent from the DPB (e.g. a non-reference B picture). */
    unsigned slot = 0;
    if (pic->base.part == NV_SECOND_FIELD) {
        slot = state->field_slot;
    } else {
        while (slot < slots && next->valid[slot]) {
            ++slot;
        }
    }
    if (slot >= slots || next->valid[slot]) {
        return -EINVAL;
    }
    p->CurrPicIdx = slot;
    p->CurrColIdx = slot;
    next->dpb_position[slot] = NV_MAX_REFERENCES;
    if (pic->first_field.state) {
        unsigned pos = free_dpb_position(p);
        if (pos == NV_MAX_REFERENCES || !state->valid[slot]) {
            return -EINVAL;
        }
        p->dpb[pos] = pic->first_field;
        p->dpb[pos].index = slot;
        p->dpb[pos].col_idx = slot;
        next->dpb_position[slot] = pos;
    }
    return 0;
}

static int h264_decode(nv_decoder *dec, const nv_picture *picture,
                        const nv_bindings *bindings)
{
    const nv_picture_h264 *pic = (const nv_picture_h264 *)picture;
    const nv_bitstream *stream = &picture->stream;
    unsigned width = pic->setup.PicWidthInMbs, height = pic->setup.FrameHeightInMbs;
    unsigned slots = pic->max_refs + 1;
    if (!slots || slots > SLOTS) {
        return -EINVAL;
    }
    uint64_t table = align_unit(sizeof pic->setup);
    size_t table_bytes = stream->count * sizeof *stream->offsets;
    uint64_t status_offset = table + align_unit(table_bytes);
    uint64_t input = status_offset + align_unit(sizeof(nvdec_status_s));
    int rc = nv_decoder_reserve(dec, input + stream->size);
    if (rc) {
        return rc;
    }
    nvdec_h264_pic_s *p = dec->cpu.ptr;
    *p = pic->setup;
    uint64_t bases[SLOTS];
    h264_state next = {0};
    rc = bind_slots(dec->private_data, pic, bindings, p, bases, &next);
    if (rc) {
        return rc;
    }

    h264_workspace w = h264_nvdec_workspace(width, height, slots);
    /* Growing the contiguous motion array discards its old contents.
     * A new sequence can change the required capacity at an IDR. */
    if ((picture->refs[0] || picture->part == NV_SECOND_FIELD) && dec->aux.region.size < w.bytes) {
        return -EINVAL;
    }
    rc = nv_decoder_reserve_aux(dec, w.bytes);
    if (rc) {
        return rc;
    }
    uint64_t base = dec->gpu.va, aux = dec->aux.va;
    if (((base | aux) & (UNIT - 1)) ||
        ((base + input + stream->size - 1) | (aux + w.bytes - 1)) >> 40) {
        return -EOVERFLOW;
    }
    const nv_plane *y = &bindings->target.layout->planes[0];
    const nv_plane *uv = &bindings->target.layout->planes[1];
    p->tileFormat = 1;
    p->pitch_luma = y->pitch;
    p->pitch_chroma = uv->pitch;
    p->luma_bot_offset = y->pitch * y->padded_rows / (2 * UNIT);
    p->chroma_top_offset = uv->offset / UNIT;
    p->chroma_frame_offset = p->chroma_top_offset;
    p->chroma_bot_offset = (uv->offset + uv->pitch * uv->padded_rows / 2) / UNIT;
    p->HistBufferSize = w.history_units;
    p->mbhist_buffer_size = w.mbhist_bytes;
    uint8_t *mem = dec->cpu.ptr;
    nvdec_status_s *status = (void *)(mem + status_offset);
    memset(status, 0, sizeof *status);
    memcpy(mem + table, stream->offsets, table_bytes);
    memcpy(mem + input, stream->data, stream->size);

    const uint32_t control =
        DRF_DEF(C9B0, _SET_CONTROL_PARAMS, _CODEC_TYPE, _H264) |
        DRF_NUM(C9B0, _SET_CONTROL_PARAMS, _GPTIMER_ON, 1) |
        DRF_NUM(C9B0, _SET_CONTROL_PARAMS, _ERR_CONCEAL_ON, 1) |
        DRF_NUM(C9B0, _SET_CONTROL_PARAMS, _MBTIMER_ON, 1);
    const struct { uint32_t method, value; } commands[] = {
        { NVC9B0_SET_CONTROL_PARAMS, control },
        { NVC9B0_SET_DRV_PIC_SETUP_OFFSET, base / UNIT },
        { NVC9B0_SET_IN_BUF_BASE_OFFSET, (base + input) / UNIT },
        { NVC9B0_SET_PICTURE_INDEX, dec->sequence + 1 },
        { NVC9B0_SET_SLICE_OFFSETS_BUF_OFFSET, (base + table) / UNIT },
        { NVC9B0_SET_COLOC_DATA_OFFSET, (aux + w.coloc_offset) / UNIT },
        { NVC9B0_SET_HISTORY_OFFSET, aux / UNIT },
        { NVC9B0_H264_SET_MBHIST_BUF_OFFSET, aux / UNIT + w.history_units },
        { NVC9B0_SET_NVDEC_STATUS_OFFSET, (base + status_offset) / UNIT },
    };
    enum { count = sizeof commands / sizeof *commands };
    uint32_t words[2 * (count + 2 * SLOTS + 1)];
    nv_cmd_writer writer;
    channel_writer_init(&writer, words, sizeof words / sizeof *words);
    for (unsigned i = 0; i < count && !rc; ++i) {
        rc = nvdec_method(&writer, commands[i].method, commands[i].value);
    }
    for (unsigned i = 0; i < slots && !rc; ++i) {
        if ((bases[i] >> 40) || (bases[i] & (UNIT - 1))) {
            return -EOVERFLOW;
        }
        rc = nvdec_method(&writer, NVC9B0_SET_PICTURE_LUMA_OFFSET0 + 4 * i, bases[i] / UNIT);
        if (!rc) {
            rc = nvdec_method(&writer, NVC9B0_SET_PICTURE_CHROMA_OFFSET0 + 4 * i, bases[i] / UNIT);
        }
    }
    if (!rc) {
        rc = nvdec_method(&writer, NVC9B0_EXECUTE, DRF_DEF(C9B0, _EXECUTE, _NOTIFY, _DISABLE));
    }
    if (!rc) {
        rc = nvdec_submit(dec, &writer, bindings);
    }
    if (rc) {
        return rc;
    }
    h264_state *state = dec->private_data;
    *state = next;
    /* PAFF submits half the frame at a time. MBAFF submits all rows. */
    unsigned expected = p->field_pic_flag ? width * height / 2 : width * height;
    if (status->mbs_in_error || status->error_status || status->slice_header_error_code ||
        status->mbs_correctly_decoded != expected) {
        return -EIO;
    }
    state->field_slot = p->CurrColIdx;
    state->field[p->CurrColIdx] = p->field_pic_flag;
    if (p->ref_pic_flag) {
        state->sequence[p->CurrColIdx] = dec->sequence;
        state->valid[p->CurrColIdx] = true;
    }
    return 0;
}

const nv_decoder_ops nv_h264_nvdec_ops = {
    .name = "h264_nvdec",
    .codec = NV_DECODE_CODEC_H264,
    .probe = nvdec_probe_nv12,
    .open = h264_open,
    .plan = nvdec_plan_nv12,
    .reference_compatible = nv_decode_matching_reference,
    .decode = h264_decode,
    .close = h264_close,
};
