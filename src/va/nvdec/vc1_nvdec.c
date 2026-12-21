#include "vc1_nvdec.h"
#include "nvdec.h"

#include <errno.h>
#include <string.h>

#include <classes/video/clc9b0.h>

#include "layout.h"
#include "video/vc1.h"

_Static_assert(sizeof(nvdec_vc1_pic_s) == 404, "VC-1 descriptor ABI");

enum { UNIT = 256, SCRATCH_BYTES = 3 * UNIT };

static uint64_t align_unit(uint64_t size)
{
    return (size + UNIT - 1) & ~(uint64_t)(UNIT - 1);
}

vc1_workspace vc1_nvdec_workspace(uint32_t width, uint32_t height)
{
    /* R620 CUVID allocates three history units per column and 192
     * co-located bytes per macroblock, rounding the row count up to even. */
    uint32_t history = 3 * width;
    uint64_t coloc = SCRATCH_BYTES + history * UNIT;
    uint64_t coloc_bytes = align_unit(192ull * width * ((height + 1) & ~1u));
    return (vc1_workspace){
        .scratch_bytes = SCRATCH_BYTES, .history_units = history,
        .coloc_offset = coloc, .bytes = coloc + coloc_bytes,
    };
}

static int vc1_nvdec_open(nv_decoder *dec)
{
    return nvdec_open(dec, NVC9B0_SET_APPLICATION_ID_ID_VC1);
}

static int vc1_nvdec_decode(nv_decoder *dec, const nv_picture *picture,
                            const nv_bindings *bindings)
{
    const nv_picture_vc1 *pic = (const nv_picture_vc1 *)picture;
    const nv_bitstream *stream = &picture->stream;
    uint32_t width = (picture->coded.width + 15) / 16;
    uint32_t height = (picture->coded.height + 15) / 16;
    vc1_workspace workspace = vc1_nvdec_workspace(width, height);
    /* In decode order the most recent anchor supplies the co-located
     * vectors for all following direct B pictures. Keep this region
     * intact across B and BI submissions, including input growth. */
    int rc = nv_decoder_reserve_aux(dec, workspace.bytes);
    if (rc) {
        return rc;
    }

    size_t table_bytes = stream->count * sizeof *stream->offsets;
    uint64_t table = align_unit(sizeof pic->setup);
    uint64_t status_offset = table + align_unit(table_bytes);
    uint64_t input = status_offset + align_unit(sizeof(nvdec_status_s));
    rc = nv_decoder_reserve(dec, input + stream->size);
    if (rc) {
        return rc;
    }

    uint64_t base = dec->gpu.va, aux = dec->aux.va;
    uint64_t dest = bindings->target.va;
    nv_image_view past = bindings->refs[VC1_FORWARD];
    nv_image_view future = bindings->refs[VC1_BACKWARD];
    uint64_t forward = past.size ? past.va : dest;
    uint64_t backward = future.size ? future.va : dest;
    uint64_t surfaces = dest | forward | backward;
    if (((base | aux | surfaces) & (UNIT - 1)) ||
        ((base + input + stream->size - 1) | (aux + workspace.bytes - 1) | surfaces) >> 40) {
        return -EOVERFLOW;
    }

    const nv_plane *y = &bindings->target.layout->planes[0];
    const nv_plane *uv = &bindings->target.layout->planes[1];
    uint8_t *mem = dec->cpu.ptr;
    nvdec_vc1_pic_s *p = dec->cpu.ptr;
    *p = pic->setup;
    p->tileFormat = 1; /* KBL, two GOBs per block */
    p->scratch_pic_buffer_size = workspace.scratch_bytes;
    p->HistBufferSize = workspace.history_units;
    p->FrameStride[0] = y->pitch;
    p->FrameStride[1] = uv->pitch;
    p->luma_bot_offset = y->pitch * y->padded_rows / (2 * UNIT);
    p->chroma_top_offset = uv->offset / UNIT;
    p->chroma_frame_offset = p->chroma_top_offset;
    p->chroma_bot_offset = (uv->offset + uv->pitch * uv->padded_rows / 2) / UNIT;
    nvdec_status_s *status = (void *)(mem + status_offset);
    memset(status, 0, sizeof *status);
    memcpy(mem + table, stream->offsets, table_bytes);
    memcpy(mem + input, stream->data, stream->size);

    const uint32_t control =
        DRF_DEF(C9B0, _SET_CONTROL_PARAMS, _CODEC_TYPE, _VC1) |
        DRF_NUM(C9B0, _SET_CONTROL_PARAMS, _GPTIMER_ON, 1) |
        DRF_NUM(C9B0, _SET_CONTROL_PARAMS, _ERROR_FRM_IDX, 1) |
        DRF_NUM(C9B0, _SET_CONTROL_PARAMS, _MBTIMER_ON, 1) |
        DRF_NUM(C9B0, _SET_CONTROL_PARAMS, _EVENT_TRACE_LOGGING_ON, 1);
    const struct { uint32_t method, value; } commands[] = {
        { NVC9B0_SET_CONTROL_PARAMS, control },
        { NVC9B0_SET_DRV_PIC_SETUP_OFFSET, base / UNIT },
        { NVC9B0_SET_IN_BUF_BASE_OFFSET, (base + input) / UNIT },
        { NVC9B0_SET_PICTURE_INDEX, dec->sequence + 1 },
        { NVC9B0_SET_SLICE_OFFSETS_BUF_OFFSET, (base + table) / UNIT },
        { NVC9B0_SET_PIC_SCRATCH_BUF_OFFSET, aux / UNIT },
        { NVC9B0_SET_HISTORY_OFFSET, (aux + workspace.scratch_bytes) / UNIT },
        { NVC9B0_SET_COLOC_DATA_OFFSET, (aux + workspace.coloc_offset) / UNIT },
        { NVC9B0_SET_NVDEC_STATUS_OFFSET, (base + status_offset) / UNIT },
        { NVC9B0_SET_PICTURE_LUMA_OFFSET0, dest / UNIT },
        { NVC9B0_SET_PICTURE_LUMA_OFFSET1, forward / UNIT },
        { NVC9B0_SET_PICTURE_LUMA_OFFSET2, backward / UNIT },
        { NVC9B0_SET_PICTURE_CHROMA_OFFSET0, dest / UNIT },
        { NVC9B0_SET_PICTURE_CHROMA_OFFSET1, forward / UNIT },
        { NVC9B0_SET_PICTURE_CHROMA_OFFSET2, backward / UNIT },
        { NVC9B0_SET_DISPLAY_BUF_LUMA_OFFSET, dest / UNIT },
        { NVC9B0_SET_DISPLAY_BUF_CHROMA_OFFSET, dest / UNIT },
        { NVC9B0_EXECUTE, DRF_DEF(C9B0, _EXECUTE, _NOTIFY, _DISABLE) },
    };
    enum { count = sizeof commands / sizeof *commands };
    uint32_t words[2 * count];
    nv_cmd_writer writer;
    channel_writer_init(&writer, words, 2 * count);
    for (unsigned i = 0; i < count; ++i) {
        rc = nvdec_method(&writer, commands[i].method, commands[i].value);
        if (rc) {
            return rc;
        }
    }
    rc = nvdec_submit(dec, &writer, bindings);
    if (rc) {
        return rc;
    }
    /* NVDEC reports the full frame macroblock count on each field. */
    if (status->mbs_in_error || status->error_status || status->slice_header_error_code ||
        (pic->type != PTYPE_SKIPPED && status->mbs_correctly_decoded != width * height)) {
        return -EIO;
    }
    return 0;
}

const nv_decoder_ops nv_vc1_nvdec_ops = {
    .name = "vc1_nvdec",
    .codec = NV_DECODE_CODEC_VC1,
    .probe = nvdec_probe_nv12,
    .open = vc1_nvdec_open,
    .plan = nvdec_plan_nv12,
    .reference_compatible = nv_decode_matching_reference,
    .decode = vc1_nvdec_decode,
    .close = nv_decoder_release,
};
