#include "kepler_video.h"
#include "mpeg2_ts.h"
#include <stdlib.h>
#include <string.h>

enum {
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

int mpeg2_kepler_submit(struct kepler_video *k, struct channel *bsp, unsigned index,
                        const struct mpeg2_picture *picture, uint64_t dest,
                        uint64_t forward, uint64_t backward)
{
    const nvdec_mpeg2_pic_s *p = &picture->setup;
    uint8_t *mem = k->memory.ptr;
    k->step = "prepare MSVLD slices";
    if (!p->slice_count || p->slice_count > 0xfff)
        return -EINVAL;
    /* Reset per-picture state only. K_COMM and K_RING persist across frames. */
    memset(mem, 0, K_INTER_PARAMS);
    memset(mem + K_VP_STATUS, 0, 0x100);
    int bytes = mpeg2_fill_slices(picture, (uint32_t *)(mem + K_SLICES),
                                  (K_VP_SETUP - K_SLICES) / 4, mem + K_STREAM, K_STREAM_BYTES);
    if (bytes < 0)
        return bytes;
    /* MSVLD takes the 16-byte sequence/picture portion with padded height
     * and no NVDEC tile-format flags. */
    nvdec_mpeg2_pic_s header = *p;
    header.FrameHeight = p->FrameHeightInMbs * 16;
    header.tileFormat = getenv("KEP_TF") ? atoi(getenv("KEP_TF")) : 0;
    enum { HEADER_OFFSET = offsetof(nvdec_mpeg2_pic_s, FrameWidth) };
    _Static_assert(offsetof(nvdec_mpeg2_pic_s, f_code) == HEADER_OFFSET + 12, "MSVLD f_code");
    memcpy(mem + K_SETUP, (const uint8_t *)&header + HEADER_OFFSET, 16);
    kepler_stream_params(k, picture->slice_bytes, bytes - picture->slice_bytes);
    struct mpeg2_vp vp = {
        .width_mb = p->PicWidthInMbs, .height_mb = p->FrameHeightInMbs,
        .pitch_y = p->pitch_luma, .pitch_uv = p->pitch_chroma,
        .y_bottom = p->luma_bot_offset, .uv_top = p->chroma_top_offset,
        .uv_bottom = p->chroma_bot_offset, .uv_frame = p->chroma_frame_offset,
        .bucket_size = 3 * p->PicWidthInMbs, .ring_size = RING_BYTES >> 8,
        .layout = getenv("KEP_LAYOUT") ? atoi(getenv("KEP_LAYOUT")) : 0,
        .alternate_scan = p->alternate_scan, .structure = p->picture_structure,
        .intra = p->picture_coding_type == MPEG2_PICTURE_I, .type = p->picture_coding_type,
        .precision = p->intra_dc_precision, .q_scale = p->q_scale_type,
        .top_first = p->top_field_first,
    };
    if (getenv("KEP_PROG")) {
        vp.y_bottom = 0;
        vp.uv_bottom = vp.uv_top;
        vp.uv_frame = vp.uv_top;
    }
    for (unsigned i = 0; i < 4; ++i)
        vp.f_code[i] = p->f_code[i];
    memcpy(vp.intra_matrix, p->quant_mat_8x8intra, 64);
    memcpy(vp.nonintra_matrix, p->quant_mat_8x8nonintra, 64);
    memcpy(mem + K_VP_SETUP, &vp, sizeof vp);

#define WORD(method, value) PB_INC(SUBCH_KEPLER_VIDEO, method, 1), (value)
#define ADDR(offset) ((k->va + (offset)) >> 8)
    const uint32_t parse[] = {
        WORD(NVC9B0_SET_APPLICATION_ID, NVC9B0_SET_APPLICATION_ID_ID_MPEG12),
        WORD(0x700, MSVLD_MPEG2_CONTROL | (p->slice_count << 4)),
        WORD(0x704, ADDR(K_STREAM_PARAMS)), WORD(0x708, ADDR(K_STREAM)),
        WORD(0x70c, ADDR(K_COMM)), WORD(0x710, index - 1),
        WORD(0x600, ADDR(K_SETUP)), WORD(0x604, ADDR(K_INTER_PARAMS)),
        WORD(0x608, ADDR(K_RING)), WORD(0x60c, RING_BYTES),
    };
    const uint32_t reconstruct[] = {
        WORD(NVC9B0_SET_APPLICATION_ID, NVC9B0_SET_APPLICATION_ID_ID_MPEG12),
        WORD(0x700, MSPDEC_MPEG2_CONTROL), WORD(0x704, index - 1),
        WORD(0x710, ADDR(K_VP_SETUP)), WORD(0x714, ADDR(K_INTER_PARAMS)),
        WORD(0x718, ADDR(K_RING)), WORD(0x71c, ADDR(K_TEMP)),
        WORD(0x720, ADDR(K_BUCKET)), WORD(0x724, ADDR(K_COMM)),
        WORD(0x72c, dest >> 8), WORD(0x730, forward >> 8), WORD(0x734, backward >> 8),
        WORD(0x708, ADDR(K_VP_STATUS)),
    };
#undef ADDR
#undef WORD
    return kepler_video_submit(k, bsp, index, parse, sizeof parse / sizeof *parse,
                                reconstruct, sizeof reconstruct / sizeof *reconstruct);
}
