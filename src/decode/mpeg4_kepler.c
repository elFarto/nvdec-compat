#include "kepler_video.h"
#include <string.h>

/* R470 GK104 MPEG-4 Part 2. MSVLD uses a compact BSP header and MSPDEC a
 * compact VP descriptor, matching the GTX 760 trace. */
struct mpeg4_bsp {
    uint16_t width, height;
    uint8_t vop_time_increment_bits, interlaced, resync_marker_disable;
};

struct mpeg4_vp {
    uint32_t width, height, stride1, stride2, ofs[6];
    uint32_t bucket_size, unknown1, unknown2, ring_size;
    uint32_t trd[2], trb[2], divx_flags;
    uint16_t fcode_forward, fcode_backward;
    uint8_t interlaced, quant_type, quarter_sample, short_video_header;
    uint8_t output_layout, ptype, rnd, alternate_scan, top_field;
    uint8_t reserved[3];
};

_Static_assert(sizeof(struct mpeg4_bsp) <= K_STREAM_PARAMS, "MPEG-4 MSVLD header");
_Static_assert(sizeof(struct mpeg4_vp) <= K_INTER_PARAMS - K_VP_SETUP,
               "MPEG-4 MSPDEC descriptor");

enum {
    RING_BYTES = 0xe1200,
    BUCKET_BYTES = 0x400,
    /* Constant fields from every GTX 760 / R470 MPEG-4 picture setup. */
    UNKNOWN1 = 0x5a000,
    UNKNOWN2 = 0x2d0,
    STREAM_PADDING = 16,
    MSVLD_MPEG4_CONTROL = 0xb0004,
    MSPDEC_MPEG4_CONTROL = 0x01001014,
};

_Static_assert(K_RING + RING_BYTES <= K_STREAM, "MPEG-4 ring bounds");
_Static_assert(K_BUCKET + BUCKET_BYTES <= K_RING, "MPEG-4 bucket bounds");

int mpeg4_kepler_submit(struct kepler_video *k, struct channel *bsp, unsigned index,
                        const nvdec_mpeg4_pic_s *p, const uint8_t *packet, size_t bytes,
                        uint64_t dest, uint64_t forward, uint64_t backward)
{
    k->step = "prepare Kepler MPEG-4 picture";
    if (!p->slice_count || p->slice_count > 0xfff)
        return -EINVAL;
    if (bytes + STREAM_PADDING > K_STREAM_BYTES)
        return -EOVERFLOW;
    if (((dest | forward | backward) >> 40) || ((k->va + K_WORKSPACE) >> 40))
        return -EOVERFLOW;

    unsigned width = (p->FrameWidth + 15) & ~15u;
    unsigned height = (p->FrameHeight + 15) & ~15u;
    uint8_t *mem = k->memory.ptr;
    /* Reset per-picture state only. K_COMM and K_RING persist across frames. */
    memset(mem, 0, K_INTER_PARAMS);
    memset(mem + K_VP_STATUS, 0, 0x100);

    memcpy(mem + K_STREAM, packet, bytes);
    memset(mem + K_STREAM + bytes, 0, STREAM_PADDING);
    kepler_stream_params(k, bytes, STREAM_PADDING);

    const struct mpeg4_bsp header = {
        .width = width, .height = height,
        .vop_time_increment_bits = p->vop_time_increment_bitcount,
        .interlaced = p->interlaced,
        .resync_marker_disable = p->resync_marker_disable,
    };
    memcpy(mem + K_SETUP, &header, sizeof header);

    const struct mpeg4_vp vp = {
        .width = width, .height = height,
        .stride1 = width, .stride2 = width,
        .ofs = {
            p->luma_top_offset, p->luma_bot_offset, p->luma_frame_offset,
            p->chroma_top_offset, p->chroma_bot_offset, p->chroma_frame_offset,
        },
        .bucket_size = 3 * (width / 16),
        .unknown1 = UNKNOWN1, .unknown2 = UNKNOWN2,
        .ring_size = RING_BYTES >> 8,
        .trd = { p->trd[0], p->trd[1] },
        .trb = { p->trb[0], p->trb[1] },
        .divx_flags = p->divx_flags,
        .fcode_forward = p->vop_fcode_forward,
        .fcode_backward = p->vop_fcode_backward,
        .interlaced = p->interlaced, .quant_type = p->quant_type,
        .quarter_sample = p->quarter_sample,
        .short_video_header = p->short_video_header,
        .output_layout = p->curr_output_memory_layout,
        .ptype = p->ptype, .rnd = p->rnd,
        .alternate_scan = p->alternate_vertical_scan_flag,
        .top_field = p->top_field_flag,
    };
    memcpy(mem + K_VP_SETUP, &vp, sizeof vp);

#define WORD(method, value) PB_INC(SUBCH_KEPLER_VIDEO, method, 1), (value)
#define ADDR(offset) ((k->va + (offset)) >> 8)
    const uint32_t parse[] = {
        WORD(NVC9B0_SET_APPLICATION_ID, NVC9B0_SET_APPLICATION_ID_ID_MPEG4),
        WORD(0x700, MSVLD_MPEG4_CONTROL | (p->slice_count << 4)),
        WORD(0x704, ADDR(K_STREAM_PARAMS)), WORD(0x708, ADDR(K_STREAM)),
        WORD(0x70c, ADDR(K_COMM)), WORD(0x710, index - 1),
        WORD(0xe00, ADDR(K_SETUP)), WORD(0xe04, ADDR(K_INTER_PARAMS)),
        WORD(0xe08, ADDR(K_RING)), WORD(0xe0c, RING_BYTES),
        WORD(0xe10, ADDR(K_BUCKET)), WORD(0xe14, BUCKET_BYTES),
    };
    const uint32_t reconstruct[] = {
        WORD(NVC9B0_SET_APPLICATION_ID, NVC9B0_SET_APPLICATION_ID_ID_MPEG4),
        WORD(0x700, MSPDEC_MPEG4_CONTROL), WORD(0x704, index - 1),
        WORD(0x710, ADDR(K_VP_SETUP)), WORD(0x714, ADDR(K_INTER_PARAMS)),
        WORD(0x718, ADDR(K_RING)), WORD(0x71c, ADDR(K_TEMP)),
        WORD(0x720, ADDR(K_BUCKET + BUCKET_BYTES)), WORD(0x724, ADDR(K_COMM)),
        WORD(0x72c, dest >> 8), WORD(0x730, forward >> 8), WORD(0x734, backward >> 8),
        WORD(0x708, ADDR(K_VP_STATUS)),
    };
#undef ADDR
#undef WORD
    return kepler_video_submit(k, bsp, index, parse, sizeof parse / sizeof *parse,
                               reconstruct, sizeof reconstruct / sizeof *reconstruct);
}
