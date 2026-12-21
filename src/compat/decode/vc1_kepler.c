#include "kepler_video.h"
#include <string.h>

#include "../../common/msvld_vc1.h"

_Static_assert(sizeof(struct vc1_bsp) <= K_STREAM_PARAMS, "VC-1 MSVLD header");
_Static_assert(sizeof(struct vc1_vp) <= K_INTER_PARAMS - K_VP_SETUP,
               "VC-1 MSPDEC descriptor");

enum {
    RING_BYTES = 0x4c000,
    BUCKET_BYTES = 0x100,
    STREAM_PADDING = 16,
    MSVLD_VC1_CONTROL = 0xb0002,
    MSPDEC_VC1_CONTROL = 0x01001012,
};

_Static_assert(K_RING + RING_BYTES <= K_STREAM, "VC-1 ring bounds");
_Static_assert(K_BUCKET + BUCKET_BYTES <= K_RING, "VC-1 bucket bounds");

int vc1_kepler_submit(struct kepler_video *k, struct channel *bsp, unsigned index,
                      const nvdec_vc1_pic_s *p, const uint8_t *packet, size_t bytes,
                      uint64_t dest, uint64_t ref)
{
    k->step = "prepare Kepler VC-1 picture";
    if (!p->slice_count || p->slice_count > 0xfff)
        return -EINVAL;
    if (bytes + STREAM_PADDING > K_STREAM_BYTES)
        return -EOVERFLOW;
    if ((dest | ref) >> 40)
        return -EOVERFLOW;

    unsigned width = (p->FrameWidth + 15) & ~15u;
    uint8_t *mem = k->memory.ptr;
    /* Reset per-picture state only. K_COMM and K_RING persist across frames. */
    memset(mem, 0, K_INTER_PARAMS);
    memset(mem + K_VP_STATUS, 0, 0x100);

    memcpy(mem + K_STREAM, packet, bytes);
    memset(mem + K_STREAM + bytes, 0, STREAM_PADDING);
    kepler_stream_params(k, bytes, STREAM_PADDING);

    const struct vc1_bsp header = msvld_vc1_header(p);
    memcpy(mem + K_SETUP, &header, sizeof header);

    const struct vc1_vp vp = {
        .bucket_size = 3 * (width / 16),
        .coloc_size = mspdec_vc1_coloc_units(width / 16, (p->FrameHeight + 15) / 16),
        .ring_size = RING_BYTES >> 8,
        .stride1 = width, .stride2 = width,
        .ofs = {
            p->luma_top_offset, p->luma_bot_offset, p->luma_frame_offset,
            p->chroma_top_offset, p->chroma_bot_offset, p->chroma_frame_offset,
        },
        .width = p->FrameWidth, .height = p->FrameHeight,
        .profile = p->profile, .loopfilter = p->loopfilter,
        .fastuvmc = p->fastuvmc, .dquant = p->dquant,
        .overlap = p->overlap, .quantizer = p->quantizer,
    };
    memcpy(mem + K_VP_SETUP, &vp, sizeof vp);

#define WORD(method, value) PB_INC(SUBCH_KEPLER_VIDEO, method, 1), (value)
#define ADDR(offset) ((k->va + (offset)) >> 8)
    const uint32_t parse[] = {
        WORD(NVC9B0_SET_APPLICATION_ID, NVC9B0_SET_APPLICATION_ID_ID_VC1),
        WORD(0x700, MSVLD_VC1_CONTROL | (p->slice_count << 4)),
        WORD(0x704, ADDR(K_STREAM_PARAMS)), WORD(0x708, ADDR(K_STREAM)),
        WORD(0x70c, ADDR(K_COMM)), WORD(0x710, index - 1),
        WORD(0x500, ADDR(K_SETUP)), WORD(0x504, ADDR(K_INTER_PARAMS)),
        WORD(0x508, ADDR(K_RING)), WORD(0x50c, RING_BYTES),
        WORD(0x510, ADDR(K_BUCKET)), WORD(0x514, BUCKET_BYTES),
    };
    const uint32_t reconstruct[] = {
        WORD(NVC9B0_SET_APPLICATION_ID, NVC9B0_SET_APPLICATION_ID_ID_VC1),
        WORD(0x700, MSPDEC_VC1_CONTROL), WORD(0x704, index - 1),
        WORD(0x710, ADDR(K_VP_SETUP)), WORD(0x714, ADDR(K_INTER_PARAMS)),
        WORD(0x718, ADDR(K_RING)), WORD(0x71c, ADDR(K_TEMP)),
        WORD(0x720, ADDR(K_BUCKET + BUCKET_BYTES)), WORD(0x724, ADDR(K_COMM)),
        WORD(0x72c, dest >> 8), WORD(0x730, ref >> 8), WORD(0x734, ref >> 8),
        WORD(0x708, ADDR(K_VP_STATUS)),
    };
#undef ADDR
#undef WORD
    return kepler_video_submit(k, bsp, index, parse, sizeof parse / sizeof *parse,
                               reconstruct, sizeof reconstruct / sizeof *reconstruct);
}
