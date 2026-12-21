#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <drm_fourcc.h>

#include "decode/vc1.h"
#include "nvdec/vc1_nvdec.h"
#include "video/vc1.h"

#define CHECK(cond)                                                        \
    do {                                                                   \
        if (!(cond)) {                                                     \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            exit(EXIT_FAILURE);                                            \
        }                                                                  \
    } while (0)

static void check_workspace(void)
{
    /* libnvcuvid.so.620.85.02 on GB205, before RM allocation rounding. */
    static const struct {
        unsigned width_mb, height_mb, history_units, coloc_bytes;
    } traces[] = {
        { 11, 9, 33, 21248 },
        { 20, 15, 60, 61440 },
        { 45, 30, 135, 259328 },
        { 44, 30, 132, 253440 },
    };
    for (unsigned i = 0; i < sizeof traces / sizeof *traces; ++i) {
        vc1_workspace w = vc1_nvdec_workspace(traces[i].width_mb, traces[i].height_mb);
        CHECK(w.scratch_bytes == 768);
        CHECK(w.history_units == traces[i].history_units);
        CHECK(w.coloc_offset == w.scratch_bytes + 256 * w.history_units);
        CHECK(w.bytes == w.coloc_offset + traces[i].coloc_bytes);
    }
}

static VAStatus send_buffer(nv_va_context *ctx, VABufferType type,
                            void *data, unsigned size, unsigned count)
{
    nv_va_buffer buffer = { .type = type, .data = data, .size = size, .count = count };
    return ctx->codec->process_buffer(ctx, &buffer);
}

int main(void)
{
    check_workspace();
    nv_surface target = { .width = 768, .height = 512, .fourcc = DRM_FORMAT_NV12 };
    nv_va_context ctx = { .codec = &nv_va_vc1_ops, .width = 720, .height = 480 };
    ctx.picture = calloc(1, ctx.codec->picture_size);
    CHECK(ctx.picture);
    ctx.picture->target = &target;
    CHECK(!ctx.codec->begin(&ctx));
    VAPictureParameterBufferVC1 params = {
        .coded_width = 720, .coded_height = 480,
        .sequence_fields.bits = { .profile = 3, .overlap = 1 },
        .picture_fields.bits.picture_type = PTYPE_B,
    };
    CHECK(send_buffer(&ctx, VAPictureParameterBufferType, &params, sizeof params, 1)
          == VA_STATUS_ERROR_UNIMPLEMENTED);
    params.picture_fields.bits.picture_type = PTYPE_I;
    params.sequence_fields.bits.interlace = 1;
    CHECK(send_buffer(&ctx, VAPictureParameterBufferType, &params, sizeof params, 1)
          == VA_STATUS_ERROR_UNIMPLEMENTED);
    params.sequence_fields.bits.interlace = 0;
    CHECK(!send_buffer(&ctx, VAPictureParameterBufferType, &params, sizeof params, 1));
    CHECK(ctx.codec->finish(&ctx) == VA_STATUS_ERROR_INVALID_PARAMETER);
    VASliceParameterBufferVC1 slices[] = {
        { .slice_data_offset = 1, .slice_data_size = 2 },
        { .slice_data_offset = 3, .slice_data_size = 8, .slice_vertical_position = 2 },
    };
    uint8_t data[] = { 0xff, 7, 8, 0, 0, 1, 0x0b, 0, 0, 3, 1 };
    CHECK(!send_buffer(&ctx, VASliceParameterBufferType, slices, sizeof *slices, 2));
    memset(slices, 0, sizeof slices);
    CHECK(!send_buffer(&ctx, VASliceDataBufferType, data, sizeof data, 1));
    CHECK(!ctx.codec->finish(&ctx));
    const nv_picture_vc1 *pic = (const nv_picture_vc1 *)ctx.picture;
    CHECK(pic->setup.profile == 2 && pic->setup.overlap == 1);
    CHECK(pic->setup.FrameWidth == 720 && pic->setup.FrameHeight == 480);
    CHECK(pic->setup.CodedWidth == 720 && pic->setup.CodedHeight == 480);
    const uint8_t expected[14 + 16] = { 0, 0, 1, 0x0d, 7, 8, 0, 0, 1, 0x0b, 0, 0, 3, 1 };
    const nv_bitstream *stream = &ctx.picture->stream;
    CHECK(pic->setup.stream_len == sizeof expected && pic->setup.slice_count == 2);
    CHECK(stream->offsets[0] == 0 && stream->offsets[1] == 6 && stream->offsets[2] == 14);
    CHECK(!memcmp(stream->data, expected, sizeof expected));
    ctx.codec->release(&ctx, false);
    free(stream->data);
    free(stream->offsets);
    free(ctx.picture);
    return 0;
}
