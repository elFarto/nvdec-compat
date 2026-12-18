#include "kepler_video.h"
#include <string.h>

/* R470 GK104 H.264. MSVLD takes separate 32-bit syntax fields, while
 * MSPDEC shares the packed flags, DPB and scaling lists with NVDEC. */
struct h264_bsp {
    uint32_t chroma_format_idc, log2_max_frame_num_minus4, pic_order_cnt_type;
    uint32_t log2_max_pic_order_cnt_lsb_minus4, delta_pic_order_always_zero_flag;
    uint32_t frame_mbs_only_flag, direct_8x8_inference_flag, width_mb, height_mb;
    uint32_t entropy_coding_mode_flag, pic_order_present_flag, reserved[3];
    uint32_t num_ref_idx_l0_active_minus1, num_ref_idx_l1_active_minus1;
    uint32_t weighted_pred_flag, weighted_bipred_idc;
    int32_t pic_init_qp_minus26;
    uint32_t deblocking_filter_control_present_flag, redundant_pic_cnt_present_flag;
    uint32_t transform_8x8_mode_flag, mbaff;
};

enum {
    VP_FLAGS = offsetof(nvdec_h264_pic_s, HistBufferSize) + sizeof(uint32_t),
    VP_END = offsetof(nvdec_h264_pic_s, num_inter_view_refs_lX),
    /* Control words and buffer sizes observed on GK104, R470.256.02. */
    MSVLD_H264_CONTROL = 0xb0003, MSPDEC_H264_CONTROL = 0x01001013,
    RING_BYTES = 0xffb00, COLOC_STRIDE = 0xff0,
    EXTRA_SLOTS = 14,
};

struct h264_vp {
    uint16_t width_mb, height_mb;
    uint32_t y_pitch, uv_pitch, y_top, y_bottom, y_frame, uv_top, uv_bottom, uv_frame;
    uint32_t coloc_stride, bucket_size, ring_size;
    uint8_t packed[VP_END - VP_FLAGS];
};

_Static_assert(offsetof(struct h264_bsp, pic_init_qp_minus26) == 0x48, "MSVLD PPS");
_Static_assert(offsetof(nvdec_h264_pic_s, dpb) - VP_FLAGS == 0x10 &&
               sizeof(struct h264_vp) == 0x220, "MSPDEC H.264 flags and DPB");
_Static_assert(K_RING + RING_BYTES <= K_STREAM && K_TEMP + 2 * COLOC_STRIDE * 256 <= K_MBHIST,
               "H.264 scratch bounds");

int h264_kepler_submit(struct kepler_video *k, struct channel *bsp, unsigned index,
                       const nvdec_h264_pic_s *p, const uint8_t *nal, size_t nal_bytes,
                       const uint64_t surfaces[2])
{
    static const uint8_t prefix[] = {0, 0, 1};
    static const uint8_t eos[] = {0,0,1,0x0b,0,0,0,0, 0,0,1,0x0b,0,0,0,0};
    k->step = "prepare Kepler H.264 slice";
    if (p->slice_count != 1 || p->CurrPicIdx >= 2 || p->CurrColIdx >= 2)
        return -ENOTSUP;
    if (nal_bytes > K_STREAM_BYTES - sizeof prefix - sizeof eos)
        return -EOVERFLOW;
    uint8_t *mem = k->memory.ptr;
    /* One slice at offset zero. MSVLD writes the intermediate data. */
    memset(mem, 0, K_INTER_PARAMS);
    memset(mem + K_VP_STATUS, 0, 0x100);
    uint8_t *stream = mem + K_STREAM;
    memcpy(stream, prefix, sizeof prefix);
    memcpy(stream + sizeof prefix, nal, nal_bytes);
    memcpy(stream + sizeof prefix + nal_bytes, eos, sizeof eos);
    kepler_stream_params(k, sizeof prefix + nal_bytes, sizeof eos);

    const struct h264_bsp header = {
        .chroma_format_idc = p->chroma_format_idc,
        .log2_max_frame_num_minus4 = p->log2_max_frame_num_minus4,
        .pic_order_cnt_type = p->pic_order_cnt_type,
        .log2_max_pic_order_cnt_lsb_minus4 = p->log2_max_pic_order_cnt_lsb_minus4,
        .delta_pic_order_always_zero_flag = p->delta_pic_order_always_zero_flag,
        .frame_mbs_only_flag = p->frame_mbs_only_flag,
        .direct_8x8_inference_flag = p->direct_8x8_inference_flag,
        .width_mb = p->PicWidthInMbs, .height_mb = p->FrameHeightInMbs,
        .entropy_coding_mode_flag = p->entropy_coding_mode_flag,
        .pic_order_present_flag = p->pic_order_present_flag,
        .num_ref_idx_l0_active_minus1 = p->num_ref_idx_l0_active_minus1,
        .num_ref_idx_l1_active_minus1 = p->num_ref_idx_l1_active_minus1,
        .weighted_pred_flag = p->weighted_pred_flag, .weighted_bipred_idc = p->weighted_bipred_idc,
        .pic_init_qp_minus26 = p->pic_init_qp_minus26,
        .deblocking_filter_control_present_flag = p->deblocking_filter_control_present_flag,
        .redundant_pic_cnt_present_flag = p->redundant_pic_cnt_present_flag,
        .transform_8x8_mode_flag = p->transform_8x8_mode_flag, .mbaff = p->MbaffFrameFlag,
    };
    memcpy(mem + K_SETUP, &header, sizeof header);
    struct h264_vp vp = {
        .width_mb = p->PicWidthInMbs, .height_mb = p->FrameHeightInMbs,
        .y_pitch = p->pitch_luma, .uv_pitch = p->pitch_chroma,
        .y_bottom = p->luma_bot_offset, .uv_top = p->chroma_top_offset,
        .uv_bottom = p->chroma_bot_offset, .uv_frame = p->chroma_frame_offset,
        .coloc_stride = COLOC_STRIDE, .bucket_size = p->HistBufferSize, .ring_size = RING_BYTES >> 8,
    };
    memcpy(vp.packed, (const uint8_t *)p + VP_FLAGS, sizeof vp.packed);
    memcpy(mem + K_VP_SETUP, &vp, sizeof vp);

#define WORD(method, value) PB_INC(SUBCH_KEPLER_VIDEO, method, 1), (value)
#define ADDR(offset) ((k->va + (offset)) >> 8)
    const uint32_t parse[] = {
        WORD(NVC9B0_SET_APPLICATION_ID, NVC9B0_SET_APPLICATION_ID_ID_H264),
        WORD(0x700, MSVLD_H264_CONTROL | (p->slice_count << 4)),
        WORD(0x704, ADDR(K_STREAM_PARAMS)), WORD(0x708, ADDR(K_STREAM)),
        WORD(0x70c, ADDR(K_COMM)), WORD(0x710, index - 1),
        WORD(0x400, ADDR(K_SETUP)), WORD(0x404, ADDR(K_INTER_PARAMS)),
        WORD(0x408, K_INTER_BYTES >> 8), WORD(0x40c, ADDR(K_RING)),
        WORD(0x410, RING_BYTES), WORD(0x414, ADDR(K_MBHIST)), WORD(0x418, K_MBHIST_BYTES),
    };
    /* The first three surface slots start at 0x72c, the remaining
     * fourteen at 0x400. Bind unused slots to the current picture. */
    uint32_t current = surfaces[p->CurrPicIdx] >> 8;
    const uint32_t initial[] = {
        WORD(NVC9B0_SET_APPLICATION_ID, NVC9B0_SET_APPLICATION_ID_ID_H264),
        WORD(0x700, MSPDEC_H264_CONTROL), WORD(0x704, index - 1),
        WORD(0x710, ADDR(K_VP_SETUP)), WORD(0x714, ADDR(K_INTER_PARAMS)),
        WORD(0x718, ADDR(K_RING)), WORD(0x71c, ADDR(K_TEMP)),
        WORD(0x720, ADDR(K_BUCKET)), WORD(0x724, ADDR(K_COMM)),
        PB_INC(SUBCH_KEPLER_VIDEO, 0x72c, 3), surfaces[0] >> 8, surfaces[1] >> 8, current,
        WORD(0x438, p->slice_count), WORD(0x708, ADDR(K_VP_STATUS)),
    };
    uint32_t reconstruct[sizeof initial / sizeof *initial + 1 + EXTRA_SLOTS];
    memcpy(reconstruct, initial, sizeof initial);
    size_t count = sizeof initial / sizeof *initial;
    reconstruct[count++] = PB_INC(SUBCH_KEPLER_VIDEO, 0x400, EXTRA_SLOTS);
    for (unsigned i = 0; i < EXTRA_SLOTS; ++i)
        reconstruct[count++] = current;
#undef ADDR
#undef WORD
    return kepler_video_submit(k, bsp, index, parse, sizeof parse / sizeof *parse,
                                reconstruct, count);
}
