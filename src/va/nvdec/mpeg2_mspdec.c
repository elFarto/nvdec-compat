#include "mpeg2_mspdec.h"
#include "mspdec.h"

#include "layout.h"
#include "video/mpeg2.h"
#include "../../common/msvld_stream.h"
#include <drm_fourcc.h>
#include <errno.h>
#include <string.h>

#include <classes/video/clc9b0.h>
#include "rm/video_classes.h"

enum {
    MB_SIZE = 16,
    ADDRESS_UNIT = 256,
    MSVLD_MAX_SLICES = (1u << 13) - 1,
    MPEG2_CODEC = 1,
    MPEG2_INTRA = 1,
    /* R470 sets these bits independently of picture size and type.
     * The meanings of MSVLD bit 19 and MSPDEC bit 24 are unknown. */
    MSVLD_RESET_COMM = 1u << 16,
    MSVLD_WATCHDOG = 1u << 17,
    MSVLD_UNKNOWN_19 = 1u << 19,
    MSPDEC_IRQ_RECORD = 1u << 4,
    MSPDEC_WATCHDOG = 1u << 12,
    MSPDEC_UNKNOWN_24 = 1u << 24,
    MSPPP_APPLICATION = 3, MSPPP_LINEAR = 1u << 12, MSPPP_CAPS = 1u << 4,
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

static bool mpeg2_mspdec_probe(const rm_profile *profile, bool cross_gpu)
{
    (void)cross_gpu;
    return nv_layout_supports_fourcc(&profile->layout, DRM_FORMAT_NV12) &&
           profile->decoder == GK104_MSVLD &&
           profile->reconstruction_class == GK104_MSPDEC &&
           profile->presentation_class == GF100_MSPPP;
}

/* MSVLD reads the slice table relative to its stream parameters. Only
 * this relative offset is fixed. All method addresses use 256-byte units. */
struct mpeg2_input {
    _Alignas(ADDRESS_UNIT) uint8_t header[16];
    _Alignas(ADDRESS_UNIT) msvld_stream params;
    _Alignas(128) uint32_t slices[];
};
_Static_assert(offsetof(struct mpeg2_input, slices) == 0x180, "MSVLD slice table");

/* Keep the communication area and intermediate data at stable offsets
 * when only the compressed size or slice count changes. Each of the three
 * MSPDEC setup slots is one address unit in the R470 MPEG-2 path. */
struct mpeg2_shared {
    uint8_t comm[4096];
    _Alignas(ADDRESS_UNIT) struct mpeg2_vp vp;
    _Alignas(ADDRESS_UNIT) uint8_t inter[ADDRESS_UNIT];
    uint8_t status[ADDRESS_UNIT];
    uint8_t temp[ADDRESS_UNIT];
    uint8_t bucket[];
};

static uint64_t align_address(uint64_t bytes)
{
    return (bytes + ADDRESS_UNIT - 1) & ~(uint64_t)(ADDRESS_UNIT - 1);
}

int mpeg2_mspdec_layout(nv_dimensions coded, const nv_bitstream *stream,
                         mpeg2_mspdec_workspace *out)
{
    if (!coded.width || !coded.height || !stream->count || !stream->size) {
        return -EINVAL;
    }
    /* MSPPP packs both dimensions into bytes. Bound the products below
     * before rounding and narrowing them to firmware fields. */
    if (coded.width > UINT8_MAX * MB_SIZE || coded.height > UINT8_MAX * MB_SIZE ||
        stream->count > MSVLD_MAX_SLICES || stream->size > UINT32_MAX) {
        return -E2BIG;
    }

    uint32_t width = (coded.width + MB_SIZE - 1) / MB_SIZE;
    uint32_t height = (coded.height + MB_SIZE - 1) / MB_SIZE;
    /* libnvcuvid 470.256.02, 0x1cb73 and 0x1da3c. The two fields
     * need equally many rows, but the row overhead uses the coded height.
     * MSVLD finishes before MSPDEC drains the ring, so size for a full
     * picture regardless of how small the compressed stream is. */
    enum { bytes_per_mb = 948, bytes_per_row = 520, min_ring = 64 * 1024 };
    uint32_t macroblocks = width * ((height + 1) & ~1u);
    uint32_t ring = bytes_per_mb * macroblocks + bytes_per_row * height;
    /* R470 0x1f3c1..0x1f3e3 packs count[11:0] into bits 15:4 and
     * count[12] into bit 20, skipping the intervening control bits. */
    uint32_t slices = ((stream->count & 0xfff) << 4) | ((stream->count >> 12) << 20);
    uint32_t table_bytes = (stream->count + 1) * sizeof *stream->offsets;
    mpeg2_mspdec_workspace w = {
        .width_mb = width, .height_mb = height,
        .parse_control = MPEG2_CODEC | slices | MSVLD_RESET_COMM |
                         MSVLD_WATCHDOG | MSVLD_UNKNOWN_19,
        .bucket_bytes = 3 * width * ADDRESS_UNIT,
        .ring_bytes = align_address(ring < min_ring ? min_ring : ring),
    };
    w.ring = offsetof(struct mpeg2_shared, bucket) + w.bucket_bytes;
    w.setup = w.ring + w.ring_bytes;
    w.stream = w.setup + align_address(offsetof(struct mpeg2_input, slices) + table_bytes);
    w.bytes = w.stream + align_address(stream->size);
    *out = w;
    return 0;
}

static int mpeg2_mspdec_decode(nv_decoder *dec, const nv_picture *picture,
                               const nv_bindings *bindings)
{
    const nv_picture_mpeg2 *pic = (const nv_picture_mpeg2 *)picture;
    const nv_layout *layout = bindings->target.layout;
    const nv_layout *dst = bindings->presentation.layout;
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
    uint64_t output = bindings->presentation.va;
    uint64_t addresses = dest | forward | backward | output;
    if ((addresses >> 40) || (addresses & (ADDRESS_UNIT - 1)) ||
        (output + dst->allocation_size - 1) >> 40) {
        return -EOVERFLOW;
    }
    mpeg2_mspdec_workspace w;
    int rc = mpeg2_mspdec_layout(picture->coded, stream, &w);
    if (rc) {
        return rc;
    }
    bool grow = dec->gpu.region.size < w.bytes;
    rc = nv_decoder_reserve(dec, w.bytes);
    if (rc) {
        return rc;
    }
    if ((dec->gpu.va & (ADDRESS_UNIT - 1)) || (dec->gpu.va + w.bytes - 1) >> 40) {
        return -EOVERFLOW;
    }
    uint8_t *mem = dec->cpu.ptr;
    struct mpeg2_shared *shared = dec->cpu.ptr;
    if (grow) {
        memset(mem, 0, w.setup);
    }
    memset(shared->status, 0, sizeof shared->status);
    struct mpeg2_input *input = (void *)(mem + w.setup);
    memset(input, 0, w.stream - w.setup);
    input->params = msvld_contiguous_stream(stream->size);
    memcpy(input->slices, stream->offsets, (stream->count + 1) * sizeof *stream->offsets);
    memcpy(mem + w.stream, stream->data, stream->size);

    nvdec_mpeg2_pic_s header = pic->setup;
    const nv_plane *luma = &layout->planes[0], *chroma = &layout->planes[1];
    uint32_t stride = luma->pitch / MB_SIZE;
    /* One field tile covers 16 bytes by 16 lines, in 256-byte address units. */
    uint32_t y_field = luma->pitch * luma->padded_rows / (2 * ADDRESS_UNIT);
    uint32_t uv_field = chroma->pitch * chroma->padded_rows / (2 * ADDRESS_UNIT);
    header.FrameWidth = w.width_mb * MB_SIZE;
    header.FrameHeight = w.height_mb * MB_SIZE;
    header.tileFormat = 0;
    enum { start = offsetof(nvdec_mpeg2_pic_s, FrameWidth) };
    _Static_assert(offsetof(nvdec_mpeg2_pic_s, f_code) == start + 12, "MSVLD header");
    memcpy(input->header, (const uint8_t *)&header + start, sizeof input->header);
    const nvdec_mpeg2_pic_s *p = &pic->setup;
    struct mpeg2_vp vp = {
        .width_mb = w.width_mb, .height_mb = w.height_mb,
        .pitch_y = luma->pitch, .pitch_uv = chroma->pitch,
        .y_bottom = y_field, .uv_top = 2 * y_field,
        .uv_bottom = 2 * y_field + uv_field, .uv_frame = 2 * y_field,
        .bucket_size = w.bucket_bytes / ADDRESS_UNIT, .ring_size = w.ring_bytes / ADDRESS_UNIT,
        .alternate_scan = p->alternate_scan, .structure = p->picture_structure,
        .intra = p->picture_coding_type == MPEG2_INTRA, .type = p->picture_coding_type,
        .precision = p->intra_dc_precision, .q_scale = p->q_scale_type,
        .top_first = p->top_field_first,
    };
    for (unsigned i = 0; i < 4; ++i) {
        vp.f_code[i] = p->f_code[i];
    }
    memcpy(vp.intra_matrix, p->quant_mat_8x8intra, sizeof vp.intra_matrix);
    memcpy(vp.nonintra_matrix, p->quant_mat_8x8nonintra, sizeof vp.nonintra_matrix);
    shared->vp = vp;

    uint32_t index = dec->sequence++;
    const rm_channel_ops *ops = dec->channel->ops;
#define ADDR(offset) ((dec->gpu.va + (offset)) >> 8)
#define SHARED(field) ADDR(offsetof(struct mpeg2_shared, field))
    /* CUVID also inserts its internal surface slot at bit 26. We bind
     * picture addresses directly and use its no-slot fallback (zero). */
    const uint32_t vp_control = MPEG2_CODEC | MSPDEC_IRQ_RECORD |
        MSPDEC_WATCHDOG | MSPDEC_UNKNOWN_24;
    const mspdec_method parse[] = {
        { NVC9B0_SET_WATCHDOG_TIMER, ops->decoder_watchdog },
        { NVC9B0_SET_APPLICATION_ID, NVC9B0_SET_APPLICATION_ID_ID_MPEG12 },
        { MSVLD_CONTROL, w.parse_control },
        { MSVLD_STREAM_PARAMS, ADDR(w.setup + offsetof(struct mpeg2_input, params)) },
        { MSVLD_STREAM, ADDR(w.stream) },
        { MSVLD_COMM, SHARED(comm) },
        { MSVLD_INDEX, index },
        { MSVLD_MPEG2_SETUP, ADDR(w.setup) },
        { MSVLD_MPEG2_INTER, SHARED(inter) },
        { MSVLD_MPEG2_RING, ADDR(w.ring) },
        { MSVLD_MPEG2_RING_BYTES, w.ring_bytes },
    };
    const mspdec_method reconstruct[] = {
        { NVC9B0_SET_WATCHDOG_TIMER, ops->reconstruction_watchdog },
        { NVC9B0_SET_APPLICATION_ID, NVC9B0_SET_APPLICATION_ID_ID_MPEG12 },
        { MSPDEC_CONTROL, vp_control },
        { MSPDEC_INDEX, index },
        { MSPDEC_SETUP, SHARED(vp) },
        { MSPDEC_INTER, SHARED(inter) },
        { MSPDEC_RING, ADDR(w.ring) },
        { MSPDEC_TEMP, SHARED(temp) },
        { MSPDEC_BUCKET, SHARED(bucket) },
        { MSPDEC_COMM, SHARED(comm) },
        { MSPDEC_TARGET, dest >> 8 },
        { MSPDEC_FORWARD, forward >> 8 },
        { MSPDEC_BACKWARD, backward >> 8 },
        { MSPDEC_STATUS, SHARED(status) },
    };
#undef SHARED
#undef ADDR

    /* MSPPP weaves the fields directly into the exported planes. Its
     * width must cover the padded pitch, even when MSPDEC decodes fewer
     * macroblocks. See docs/msppp.md. */
    uint32_t y = output >> 8, uv = (output + dst->planes[1].offset) >> 8;
    uint32_t in = dest >> 8;
    uint32_t pitches = (stride << 24) | (stride << 16);
    const mspdec_method present[] = {
        { NVC9B0_SET_APPLICATION_ID, MSPPP_APPLICATION },
        { NVC9B0_SET_WATCHDOG_TIMER, ops->reconstruction_watchdog },
        { MSPPP_OUTPUT_LAYOUT, pitches | MSPPP_LINEAR },
        { MSPPP_INPUT_LAYOUT, pitches | (w.height_mb << 8) | stride },
        { MSPPP_IN_Y_TOP, in },
        { MSPPP_IN_Y_BOTTOM, in + y_field },
        { MSPPP_IN_UV_TOP, in + vp.uv_top },
        { MSPPP_IN_UV_BOTTOM, in + vp.uv_bottom },
        { MSPPP_OUT_Y_TOP, y },
        { MSPPP_OUT_Y_BOTTOM, y + y_field },
        { MSPPP_OUT_UV_TOP, uv },
        { MSPPP_OUT_UV_BOTTOM, uv + uv_field },
        { MSPPP_INDEX, index + 1 },
        { MSPPP_FLAGS, MSPPP_CAPS },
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
    .plan = mspdec_plan_nv12,
    .reference_compatible = nv_decode_matching_reference,
    .decode = mpeg2_mspdec_decode,
    .close = nv_decoder_release,
};
