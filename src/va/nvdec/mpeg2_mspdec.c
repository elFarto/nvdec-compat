#include "mpeg2_mspdec.h"
#include "mspdec.h"

#include "video/mpeg2.h"
#include "../../common/msvld_stream.h"
#include <drm_fourcc.h>
#include <errno.h>
#include <string.h>

#include <classes/video/clc9b0.h>
#include "rm/video_classes.h"

/* Shared MSVLD/MSPDEC workspace from the GK104 fixture traces. */
enum {
    MSPDEC_SETUP = 0, MSPDEC_STREAM_PARAMS = 0x100, MSPDEC_SLICES = 0x180, MSPDEC_VP_SETUP = 0x2000,
    MSPDEC_INTER_PARAMS = 0x2300, MSPDEC_VP_STATUS = 0x22300,
    MSPDEC_COMM = 0x30000, MSPDEC_TEMP = 0x50000, MSPDEC_BUCKET = 0x251100,
    /* Three 256-byte units per macroblock column. Reserve the entire
     * 8-bit stride range so the bucket cannot overlap the ring. */
    BUCKET_UNITS_PER_MB = 3,
    MSPDEC_RING = 0x290000,
    MSPDEC_STREAM_BYTES = 0x400000,
    MSPPP_APPLICATION = 3, MSPPP_LINEAR = 0x1000, MSPPP_CAPS = 0x10,
    MIN_RING_BYTES = 1u << 20,
    MSVLD_MPEG2_CONTROL = 0xb0001, MSPDEC_MPEG2_CONTROL = 0x01001011,
};

_Static_assert(MSPDEC_BUCKET + BUCKET_UNITS_PER_MB * 256 * 256 <= MSPDEC_RING,
               "MSPDEC bucket bounds");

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

static bool mpeg2_mspdec_probe(const rm_profile *profile, bool cross_gpu)
{
    (void)cross_gpu;
    return nv_layout_supports_fourcc(&profile->layout, DRM_FORMAT_NV12) &&
           profile->decoder == GK104_MSVLD &&
           profile->reconstruction_class == GK104_MSPDEC &&
           profile->presentation_class == GF100_MSPPP;
}

static int mpeg2_mspdec_requirements(const nv_decoder *dec, const nv_picture *pic,
                                     nv_decode_requirements *out)
{
    (void)pic;
    (void)dec;
    *out = (nv_decode_requirements){
        .fourcc = DRM_FORMAT_NV12,
        .output = NV_OUTPUT_MSPPP,
    };
    return 0;
}

/* MSVLD completes before MSPDEC starts draining the intermediate ring.
 * The 0xe1200-byte fixture ring stalls at 4K. Budget one 256-byte unit
 * per macroblock, rounded up to a power of two, and reuse larger mappings.
 * This is an empirical sizing rule, not a firmware worst-case bound. */
static int mpeg2_mspdec_workspace(nv_decoder *dec, uint32_t width_mb,
                                  uint32_t height_mb, uint32_t *ring_bytes)
{
    uint32_t bytes = MIN_RING_BYTES;
    while (bytes < width_mb * height_mb * 256u) {
        bytes *= 2;
    }
    uint64_t required = MSPDEC_RING + bytes + MSPDEC_STREAM_BYTES;
    if (dec->gpu.region.size < required) {
        int rc = nv_decoder_reserve(dec, required);
        if (rc) {
            return rc;
        }
        memset(dec->cpu.ptr, 0, required);
    }
    if ((dec->gpu.va & 255) || (dec->gpu.va + dec->gpu.region.size - 1) >> 40) {
        return -EOVERFLOW;
    }
    *ring_bytes = dec->gpu.region.size - MSPDEC_RING - MSPDEC_STREAM_BYTES;
    return 0;
}

static int mpeg2_mspdec_decode(nv_decoder *dec, const nv_picture *picture,
                               const nv_bindings *bindings)
{
    const nv_picture_mpeg2 *pic = (const nv_picture_mpeg2 *)picture;
    const nv_layout *layout = bindings->target.layout;
    const nv_layout *dst = bindings->dst.layout;
    if (!dst || layout->planes[0].pitch != dst->planes[0].pitch ||
        dst->planes[1].pitch != dst->planes[0].pitch) {
        return -EINVAL;
    }
    const nv_bitstream *stream = &pic->base.stream;
    nv_image_view fwd = bindings->refs[MPEG2_FORWARD];
    nv_image_view bwd = bindings->refs[MPEG2_BACKWARD];
    uint64_t dest = bindings->target.va;
    uint64_t forward = fwd.size ? fwd.va : dest;
    uint64_t backward = bwd.size ? bwd.va : forward;
    uint64_t output = bindings->dst.va;
    uint64_t addresses = dest | forward | backward | output;
    if ((addresses >> 40) || (addresses & 255) ||
        (output + dst->allocation_size - 1) >> 40) {
        return -EOVERFLOW;
    }
    if (!stream->count || stream->size > MSPDEC_STREAM_BYTES ||
        stream->count >= (MSPDEC_VP_SETUP - MSPDEC_SLICES) / sizeof *stream->offsets ||
        layout->planes[0].pitch / 16 > 255) {
        return -E2BIG;
    }
    uint32_t width = (picture->coded.width + 15) / 16;
    uint32_t height = (picture->coded.height + 15) / 16;
    uint32_t ring_bytes;
    int rc = mpeg2_mspdec_workspace(dec, width, height, &ring_bytes);
    if (rc) {
        return rc;
    }
    uint32_t stream_offset = MSPDEC_RING + ring_bytes;
    uint8_t *mem = dec->cpu.ptr;
    memset(mem, 0, MSPDEC_INTER_PARAMS);
    memset(mem + MSPDEC_VP_STATUS, 0, 0x100);
    memcpy(mem + stream_offset, stream->data, stream->size);
    memcpy(mem + MSPDEC_SLICES, stream->offsets, (stream->count + 1) * sizeof *stream->offsets);
    msvld_stream params = msvld_contiguous_stream(stream->size);
    memcpy(mem + MSPDEC_STREAM_PARAMS, &params, sizeof params);

    nvdec_mpeg2_pic_s header = pic->setup;
    uint32_t stride = layout->planes[0].pitch / 16;
    /* One field tile covers 16 bytes by 16 lines, in 256-byte address units. */
    uint32_t y_field = layout->planes[1].offset / (2 * 256);
    uint32_t uv_field = (layout->image_size - layout->planes[1].offset) / (2 * 256);
    header.FrameHeight = height * 16;
    header.tileFormat = 0;
    enum { start = offsetof(nvdec_mpeg2_pic_s, FrameWidth) };
    _Static_assert(offsetof(nvdec_mpeg2_pic_s, f_code) == start + 12, "MSVLD header");
    memcpy(mem + MSPDEC_SETUP, (const uint8_t *)&header + start, 16);
    const nvdec_mpeg2_pic_s *p = &pic->setup;
    struct mpeg2_vp vp = {
        .width_mb = width, .height_mb = height,
        .pitch_y = stride * 16, .pitch_uv = stride * 16,
        .y_bottom = y_field, .uv_top = 2 * y_field,
        .uv_bottom = 2 * y_field + uv_field, .uv_frame = 2 * y_field,
        .bucket_size = BUCKET_UNITS_PER_MB * width, .ring_size = ring_bytes >> 8,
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
    memcpy(mem + MSPDEC_VP_SETUP, &vp, sizeof vp);

    uint32_t index = dec->sequence++;
    const rm_channel_ops *ops = dec->channel->ops;
#define ADDR(offset) ((dec->gpu.va + (offset)) >> 8)
    const mspdec_method parse[] = {
        { NVC9B0_SET_WATCHDOG_TIMER, ops->decoder_watchdog },
        { NVC9B0_SET_APPLICATION_ID, NVC9B0_SET_APPLICATION_ID_ID_MPEG12 },
        { 0x700, MSVLD_MPEG2_CONTROL | (stream->count << 4) },
        { 0x704, ADDR(MSPDEC_STREAM_PARAMS) }, { 0x708, ADDR(stream_offset) },
        { 0x70c, ADDR(MSPDEC_COMM) }, { 0x710, index },
        { 0x600, ADDR(MSPDEC_SETUP) }, { 0x604, ADDR(MSPDEC_INTER_PARAMS) },
        { 0x608, ADDR(MSPDEC_RING) }, { 0x60c, ring_bytes },
    };
    const mspdec_method reconstruct[] = {
        { NVC9B0_SET_WATCHDOG_TIMER, ops->reconstruction_watchdog },
        { NVC9B0_SET_APPLICATION_ID, NVC9B0_SET_APPLICATION_ID_ID_MPEG12 },
        { 0x700, MSPDEC_MPEG2_CONTROL }, { 0x704, index },
        { 0x710, ADDR(MSPDEC_VP_SETUP) }, { 0x714, ADDR(MSPDEC_INTER_PARAMS) },
        { 0x718, ADDR(MSPDEC_RING) }, { 0x71c, ADDR(MSPDEC_TEMP) },
        { 0x720, ADDR(MSPDEC_BUCKET) }, { 0x724, ADDR(MSPDEC_COMM) },
        { 0x72c, dest >> 8 }, { 0x730, forward >> 8 }, { 0x734, backward >> 8 },
        { 0x708, ADDR(MSPDEC_VP_STATUS) },
    };
#undef ADDR

    /* MSPPP weaves the fields directly into the exported planes. Its
     * width must cover the padded pitch, even when MSPDEC decodes fewer
     * macroblocks. See docs/msppp.md. */
    uint32_t y = output >> 8, uv = (output + dst->planes[1].offset) >> 8;
    uint32_t in = dest >> 8;
    const mspdec_method present[] = {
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
    return mspdec_submit(dec, parse, sizeof parse / sizeof *parse,
                         reconstruct, sizeof reconstruct / sizeof *reconstruct,
                         present, sizeof present / sizeof *present);
}

const nv_decoder_ops nv_mpeg2_mspdec_ops = {
    .name = "mpeg2_mspdec",
    .codec = NV_DECODE_CODEC_MPEG2,
    .probe = mpeg2_mspdec_probe,
    .open = mspdec_open,
    .requirements = mpeg2_mspdec_requirements,
    .decode = mpeg2_mspdec_decode,
    .close = nv_decoder_release,
};
