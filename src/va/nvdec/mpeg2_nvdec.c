#include "mpeg2_nvdec.h"

#include <errno.h>
#include <string.h>

#include <classes/video/clc9b0.h>

_Static_assert(sizeof(nvdec_mpeg2_pic_s) == 0x158, "MPEG-2 descriptor ABI");

int nv_mpeg2_nvdec_open(nv_decoder *dec, rm_device *dev)
{
    return nv_decoder_open(dec, dev, NVC9B0_SET_APPLICATION_ID_ID_MPEG12);
}

int nv_mpeg2_nvdec_decode(nv_decoder *dec, const nv_picture_mpeg2 *pic,
                          const nv_layout *layout)
{
    const nv_bitstream *stream = &pic->base.stream;
    /* All three input addresses are expressed in 256-byte units. */
    const size_t table = 0x200;
    size_t table_bytes = (stream->count + 1) * sizeof *stream->offsets;
    uint64_t input = (table + table_bytes + 255ull) & ~255ull;
    int rc = nv_decoder_reserve(dec, input + stream->size);
    if (rc) {
        return rc;
    }
    const nv_surface *target = pic->base.target;
    uint64_t dest = target->decode->gpu.va;
    uint64_t forward = pic->forward ? pic->forward->decode->gpu.va : dest;
    uint64_t backward = pic->backward ? pic->backward->decode->gpu.va : forward;
    uint64_t setup = dec->gpu.va;
    uint64_t addresses = dest | forward | backward | setup | (setup + input);
    if ((addresses >> 40) || (addresses & 255)) {
        return -EOVERFLOW;
    }

    const nv_plane *y = &layout->planes[0], *uv = &layout->planes[1];
    nvdec_mpeg2_pic_s *p = dec->cpu.ptr;
    *p = pic->setup;
    p->tileFormat = 1; /* KBL */
    p->gob_height = 0; /* two GOBs */
    p->PicWidthInMbs = (dec->coded.width + 15) / 16;
    p->FrameHeightInMbs = (dec->coded.height + 15) / 16;
    p->pitch_luma = y->pitch;
    p->pitch_chroma = uv->pitch;
    p->luma_bot_offset = (y->pitch * y->padded_rows / 2) >> 8;
    p->chroma_top_offset = uv->offset >> 8;
    p->chroma_frame_offset = p->chroma_top_offset;
    p->chroma_bot_offset = (uv->offset + uv->pitch * uv->padded_rows / 2) >> 8;
    memcpy((uint8_t *)p + table, stream->offsets, table_bytes);
    memcpy((uint8_t *)p + input, stream->data, stream->size);

    const uint32_t control =
        DRF_DEF(C9B0, _SET_CONTROL_PARAMS, _CODEC_TYPE, _MPEG2) |
        DRF_NUM(C9B0, _SET_CONTROL_PARAMS, _GPTIMER_ON, 1) |
        DRF_NUM(C9B0, _SET_CONTROL_PARAMS, _ERR_CONCEAL_ON, 1) |
        DRF_NUM(C9B0, _SET_CONTROL_PARAMS, _ERROR_FRM_IDX, 1) |
        DRF_NUM(C9B0, _SET_CONTROL_PARAMS, _MBTIMER_ON, 1);
    const struct { uint32_t method, value; } commands[] = {
        { NVC9B0_SET_CONTROL_PARAMS, control },
        { NVC9B0_SET_IN_BUF_BASE_OFFSET, (setup + input) >> 8 },
        { NVC9B0_SET_DRV_PIC_SETUP_OFFSET, setup >> 8 },
        { NVC9B0_SET_SLICE_OFFSETS_BUF_OFFSET, (setup + table) >> 8 },
        { NVC9B0_SET_PICTURE_LUMA_OFFSET0, dest >> 8 },
        { NVC9B0_SET_PICTURE_CHROMA_OFFSET0, dest >> 8 },
        { NVC9B0_SET_PICTURE_LUMA_OFFSET1, forward >> 8 },
        { NVC9B0_SET_PICTURE_CHROMA_OFFSET1, forward >> 8 },
        { NVC9B0_SET_PICTURE_LUMA_OFFSET2, backward >> 8 },
        { NVC9B0_SET_PICTURE_CHROMA_OFFSET2, backward >> 8 },
        { NVC9B0_SET_PICTURE_INDEX, dec->sequence + 1 },
        { NVC9B0_EXECUTE, DRF_DEF(C9B0, _EXECUTE, _NOTIFY, _DISABLE) },
    };
    enum { count = sizeof commands / sizeof *commands };
    uint32_t words[2 * count];
    nv_cmd_writer writer;
    channel_writer_init(&writer, words, 2 * count);
    for (unsigned i = 0; i < count; ++i) {
        rc = nv_decoder_method(&writer, commands[i].method, commands[i].value);
        if (rc) {
            return rc;
        }
    }
    return nv_decoder_submit(dec, &writer, target, layout);
}
