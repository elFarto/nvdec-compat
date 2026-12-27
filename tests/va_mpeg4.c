#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <drm_fourcc.h>

#include "decode/mpeg4.h"
#include "decode/mpeg4_packet.h"
#include "nvdec/mpeg4_mspdec.h"
#include "nvdec/mpeg4_nvdec.h"
#include "video/mpeg4.h"

#define CHECK(cond) do { if (!(cond)) { \
    fprintf(stderr, "line %d: %s failed\n", __LINE__, #cond); \
    exit(EXIT_FAILURE); \
} } while (0)

static unsigned read_bits(const uint8_t *data, unsigned *pos, unsigned count)
{
    unsigned value = 0;
    while (count--) {
        unsigned bit = (*pos)++;
        value = (value << 1) | ((data[bit / 8] >> (7 - bit % 8)) & 1);
    }
    return value;
}

static void check_alignment(unsigned offset, unsigned resolution, unsigned time_bits)
{
    const nv_va_codec_ops *ops = &nv_va_mpeg4_ops;
    nv_surface target = { .width = 320, .height = 240, .fourcc = DRM_FORMAT_NV12 };
    nv_va_context ctx = { .width = 320, .height = 240, .picture = calloc(1, ops->picture_size) };
    ctx.state = calloc(1, ops->state_size);
    CHECK(ctx.picture && ctx.state);
    ctx.picture->target = &target;
    CHECK(ops->begin(&ctx) == VA_STATUS_SUCCESS);

    VAPictureParameterBufferMPEG4 params = {
        .vop_width = 320, .vop_height = 240, .quant_precision = 5,
        .vol_fields.bits = { .chroma_format = 1, .obmc_disable = 1 },
        .vop_fields.bits = { .intra_dc_vlc_thr = 6 },
        .vop_time_increment_resolution = resolution,
    };
    nv_va_buffer param = { .type = VAPictureParameterBufferType, .count = 1,
                           .size = sizeof params, .data = &params };
    params.vol_fields.bits.data_partitioned = 1;
    CHECK(ops->process_buffer(&ctx, &param) == VA_STATUS_ERROR_UNIMPLEMENTED);
    params.vol_fields.bits.data_partitioned = 0;
    params.vol_fields.bits.sprite_enable = 2;
    params.vop_fields.bits.vop_coding_type = 3;
    params.vop_fcode_forward = 1;
    CHECK(ops->process_buffer(&ctx, &param) == VA_STATUS_ERROR_UNIMPLEMENTED);
    params.vop_fields.bits.vop_coding_type = MPEG4_I;
    params.vol_fields.bits.quant_type = 1;
    params.vol_fields.bits.quarter_sample = 1;
    params.vol_fields.bits.interlaced = offset & 1;
    params.vop_fields.bits.top_field_first = 1;
    params.vop_fields.bits.alternate_vertical_scan_flag = 1;
    VAIQMatrixBufferMPEG4 iq = { .load_intra_quant_mat = 1 };
    for (unsigned i = 0; i < 64; ++i) {
        iq.intra_quant_mat[i] = i + 1;
    }
    nv_va_buffer matrix = { .type = VAIQMatrixBufferType, .count = 1,
                            .size = sizeof iq, .data = &iq };
    CHECK(ops->process_buffer(&ctx, &matrix) == VA_STATUS_SUCCESS);
    CHECK(ops->process_buffer(&ctx, &param) == VA_STATUS_SUCCESS);
    uint8_t bytes[] = { 0, 0xff, 0xa5, 0x76, 0x89, 0 };
    VASliceParameterBufferMPEG4 slice = {
        .slice_data_size = 4, .slice_data_offset = 1, .macroblock_offset = 8 + offset,
        .quant_scale = 17, .slice_data_flag = VA_SLICE_DATA_FLAG_ALL,
    };
    nv_va_buffer sp = { .type = VASliceParameterBufferType, .count = 1,
                        .size = sizeof slice, .data = &slice };
    nv_va_buffer data = { .type = VASliceDataBufferType, .count = 1,
                          .size = sizeof bytes, .data = bytes };
    if (offset & 2) {
        slice.slice_data_size = 2;
        slice.slice_data_flag = VA_SLICE_DATA_FLAG_BEGIN;
        CHECK(ops->process_buffer(&ctx, &sp) == VA_STATUS_SUCCESS);
        CHECK(ops->process_buffer(&ctx, &data) == VA_STATUS_SUCCESS);
        slice.slice_data_offset = 3;
        slice.slice_data_flag = VA_SLICE_DATA_FLAG_END;
    }
    CHECK(ops->process_buffer(&ctx, &sp) == VA_STATUS_SUCCESS);
    CHECK(ops->process_buffer(&ctx, &data) == VA_STATUS_SUCCESS);
    CHECK(ops->finish(&ctx) == VA_STATUS_SUCCESS);

    const nvdec_mpeg4_pic_s *setup = &((nv_picture_mpeg4 *)ctx.picture)->setup;
    CHECK(setup->quarter_sample && setup->quant_type);
    CHECK(setup->intra_quant_mat[8] == 3 && setup->nonintra_quant_mat[63] == 33);
    CHECK(setup->interlaced == (offset & 1));
    const nv_bitstream *stream = &ctx.picture->stream;
    CHECK(stream->count == 1 && stream->size >= 24);
    const uint8_t *vop = stream->data;
    unsigned pos = 0;
    CHECK(read_bits(vop, &pos, 32) == 0x1b6);
    CHECK(read_bits(vop, &pos, 2) == MPEG4_I);
    while (read_bits(vop, &pos, 1)) {
        CHECK(pos <= 41);
    }
    CHECK(read_bits(vop, &pos, 1) == 1);
    CHECK(read_bits(vop, &pos, time_bits) == 0);
    CHECK(read_bits(vop, &pos, 2) == 3);
    CHECK(read_bits(vop, &pos, 3) == 6);
    if (setup->interlaced) {
        CHECK(read_bits(vop, &pos, 2) == 3);
    }
    CHECK(read_bits(vop, &pos, 5) == 17);
    CHECK(pos % 8 == offset);
    CHECK(read_bits(vop, &pos, 24 - offset) == (0xa57689u & (0xffffffu >> offset)));
    CHECK(pos / 8 + 16 == stream->size);
    CHECK(!memcmp(vop + pos / 8, (uint8_t[16]){0}, 16));
    ops->release(&ctx, false);
    free(stream->data);
    free(stream->offsets);
    free(ctx.picture);
    free(ctx.state);
}

/* Independent one-macroblock packets. The first two encode a neutral
 * intra MB. The last adds one positive AC coefficient per luma block. */
static void check_packet(const uint8_t *input, size_t size, bool reversible, bool h263,
                         const uint8_t *expected, size_t bytes)
{
    nv_picture_mpeg4 pic = { .base.coded = {16, 16}, .setup.vop_fcode_forward = 1 };
    nv_bitstream *stream = &pic.base.stream;
    stream->data = malloc(size);
    CHECK(stream->data);
    memcpy(stream->data, input, size);
    for (size_t i = 0; i < size; ++i) {
        stream->size = i;
        CHECK(nv_va_mpeg4_repack(&pic, 0, 4, reversible, h263) ==
              VA_STATUS_ERROR_INVALID_PARAMETER);
        CHECK(!memcmp(stream->data, input, size));
    }
    stream->size = size;
    CHECK(nv_va_mpeg4_repack(&pic, 0, 4, reversible, h263) == VA_STATUS_SUCCESS);
    CHECK(stream->size == bytes && !memcmp(stream->data, expected, bytes));
    free(stream->data);
}

static void check_packets(void)
{
    const uint8_t partitioned[] = { 0xb6, 0xdf, 0xeb, 0x00, 0x11, 0xbf };
    const uint8_t short_header[] = { 0x9f, 0xff, 0xff, 0xff, 0xff, 0xff, 0xfb };
    const uint8_t neutral[] = { 0x8d, 0xb6, 0xfd };
    const uint8_t reversible[] = { 0xb6, 0xdf, 0xeb, 0x00, 0x17, 0x6b, 0x5a, 0xcf };
    const uint8_t escaped[] = {
        0xb6, 0x0f, 0x81, 0x00, 0x1b, 0x07, 0xc0, 0x80, 0x0d,
        0x83, 0xe0, 0x40, 0x06, 0xc1, 0xf0, 0x20, 0x03, 0xf7,
    };
    check_packet(partitioned, sizeof partitioned, false, false, neutral, sizeof neutral);
    check_packet(short_header, sizeof short_header, false, true, neutral, sizeof neutral);
    check_packet(reversible, sizeof reversible, true, false, escaped, sizeof escaped);
}

int main(void)
{
    CHECK(nv_mpeg4_nvdec_ops.async_safe);
    CHECK(nv_mpeg4_mspdec_ops.async_safe);
    check_packets();
    for (unsigned i = 0; i < 8; ++i) {
        check_alignment(i, 1, 1);
        check_alignment(i, 30, 5);
        check_alignment(i, 65535, 16);
    }
    return 0;
}
