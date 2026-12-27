#include <drm_fourcc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "decode/h264.h"
#include "driver.h"
#include "fourcc.h"
#include "nvdec/h264.h"
#include "nvdec/h264_mspdec.h"
#include "nvdec/h264_new_nvdec.h"
#include "nvdec/h264_nvdec.h"
#include "video/h264.h"
#include "../src/common/msvld_h264.h"

#define CHECK(cond)                                                        \
    do {                                                                   \
        if (!(cond)) {                                                     \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            exit(EXIT_FAILURE);                                            \
        }                                                                  \
    } while (0)

static VAStatus send_buffer(nv_va_context *ctx, VABufferType type,
                            void *data, unsigned size, unsigned count)
{
    nv_va_buffer buffer = { .type = type, .data = data, .size = size, .count = count };
    return ctx->codec->process_buffer(ctx, &buffer);
}

static void check_workspace(void)
{
    h264_workspace w = h264_get_workspace(40, 23, 2);
    CHECK(w.history_units == 0x78 && w.mbhist_bytes == 0x1100);
    CHECK(w.coloc_offset == 0x8900 && w.coloc_stride == 0xf0 * 256);
    CHECK(msvld_h264_ring_bytes(40, 23) == 0xffb00);
    CHECK(4 * H264_INTER_BYTES_PER_SLICE == 0x800);
    CHECK(w.bytes == w.coloc_offset + 2 * 61440);
    w = h264_get_workspace(25, 17, 17);
    CHECK(w.bytes == w.coloc_offset + 17 * 28928);
    w = h264_get_workspace(120, 68, 5);
    CHECK(w.bytes == w.coloc_offset + 5 * 522240);
}

static void check_state_finalize(void)
{
    h264_state state = {
        .legacy = true,
        .field_slot = 0,
        .valid = { true },
        .sequence = { 5 },
    };
    nvdec_h264_pic_s p = {
        .CurrColIdx = 2,
        .field_pic_flag = 1,
        .ref_pic_flag = 1,
    };
    h264_state next = {0};
    h264_finalize_state(&next, &state, &p, 7);
    CHECK(next.legacy && next.field_slot == 2 && next.field[2]);
    CHECK(next.valid[2] && next.sequence[2] == 7);
    nv_decoder dec = { .private_data = &state };
    h264_commit_state(&dec, &next);
    CHECK(state.field_slot == 2 && state.valid[2] && state.sequence[2] == 7);
}

static void check_fields(nv_driver *drv, VASurfaceID target)
{
    nv_va_context ctx = { .config.desc.profile = VAProfileH264Main, .config.desc.bit_depth = 8,
                          .drv = drv, .codec = &nv_va_h264_ops, .width = 400, .height = 288 };
    ctx.state = calloc(1, ctx.codec->state_size);
    ctx.picture = calloc(1, ctx.codec->picture_size);
    CHECK(ctx.state && ctx.picture);
    nv_surface *surface = nv_va_surface_pool_get(&drv->surfaces, target);
    CHECK(surface);
    nv_picture_h264 *pic = (nv_picture_h264 *)ctx.picture;
    VAPictureParameterBufferH264 params = {
        .picture_width_in_mbs_minus1 = 24, .picture_height_in_mbs_minus1 = 17,
        .seq_fields.bits = { .chroma_format_idc = 1, .mb_adaptive_frame_field_flag = 1 },
        .pic_fields.bits = { .reference_pic_flag = 1 },
        .CurrPic = { .picture_id = target, .TopFieldOrderCnt = 4, .BottomFieldOrderCnt = 5 },
        .num_ref_frames = 1, .frame_num = 2,
    };
    for (unsigned i = 0; i < NV_MAX_REFERENCES; ++i) {
        params.ReferenceFrames[i].flags = VA_PICTURE_H264_INVALID;
    }
    ctx.picture->target = surface;
    CHECK(!send_buffer(&ctx, VAPictureParameterBufferType, &params, sizeof params, 1));
    CHECK(pic->base.part == NV_FRAME && pic->setup.MbaffFrameFlag && pic->mbaff_stream);
    CHECK(msvld_h264_header(&pic->setup).mbaff);
    ctx.codec->release(&ctx, true);

    /* A bottom-first pair still uses one target. Reject duplicate parity
     * and mismatched frame numbers without consuming the pending field. */
    params.pic_fields.bits.field_pic_flag = 1;
    for (unsigned bottom = 0; bottom <= 1; ++bottom) {
        memset(ctx.picture, 0, ctx.codec->picture_size);
        ctx.picture->target = surface;
        params.ReferenceFrames[0].flags = VA_PICTURE_H264_INVALID;
        unsigned first = bottom ? VA_PICTURE_H264_BOTTOM_FIELD : VA_PICTURE_H264_TOP_FIELD;
        params.CurrPic.flags = first;
        CHECK(!send_buffer(&ctx, VAPictureParameterBufferType, &params, sizeof params, 1));
        CHECK(pic->base.part == NV_FIRST_FIELD && !pic->setup.MbaffFrameFlag);
        CHECK(pic->setup.bottom_field_flag == bottom && !pic->setup.second_field);
        struct h264_bsp header = msvld_h264_header(&pic->setup);
        CHECK(!header.mbaff && header.field_pic_flag && header.bottom_field_flag == bottom);
        ctx.codec->release(&ctx, true);

        memset(ctx.picture, 0, ctx.codec->picture_size);
        ctx.picture->target = surface;
        CHECK(send_buffer(&ctx, VAPictureParameterBufferType, &params, sizeof params, 1)
              == VA_STATUS_ERROR_INVALID_PARAMETER);
        ctx.codec->release(&ctx, false);
        params.ReferenceFrames[0] = params.CurrPic;
        params.ReferenceFrames[0].flags |= VA_PICTURE_H264_SHORT_TERM_REFERENCE;
        params.ReferenceFrames[0].frame_idx = params.frame_num;
        params.CurrPic.flags = bottom ? VA_PICTURE_H264_TOP_FIELD : VA_PICTURE_H264_BOTTOM_FIELD;
        ++params.frame_num;
        CHECK(send_buffer(&ctx, VAPictureParameterBufferType, &params, sizeof params, 1)
              == VA_STATUS_ERROR_INVALID_PARAMETER);
        ctx.codec->release(&ctx, false);
        --params.frame_num;
        CHECK(!send_buffer(&ctx, VAPictureParameterBufferType, &params, sizeof params, 1));
        CHECK(pic->base.part == NV_SECOND_FIELD && pic->setup.second_field);
        CHECK(pic->setup.bottom_field_flag != bottom && !pic->base.refs[0]);
        CHECK(pic->first_field.state == (1u << bottom) && pic->first_field.is_field);
        CHECK(pic->first_field.FieldOrderCnt[0] == 4 + bottom);
        CHECK(pic->first_field.FieldOrderCnt[1] == 4 + bottom);
        ctx.codec->release(&ctx, true);
    }
    surface_unref(surface);
    free(ctx.picture);
    free(ctx.state);
}

static void check_attributes(nv_driver* drv)
{
    VASurfaceAttrib attrs[8];
    unsigned count = 8;
    CHECK(!nv_va_h264_ops.surface_attributes(&drv->profiles.hardware.codecs[NV_DECODE_CODEC_H264], attrs, &count));
    CHECK(count == 4);
    bool nv12 = false, p010 = false, p208 = false, p210 = false;
    for (unsigned i = 0; i < count; ++i) {
        if (attrs[i].type == VASurfaceAttribPixelFormat) {
            uint32_t fourcc = (uint32_t)attrs[i].value.value.i;
            nv12 |= fourcc == VA_FOURCC_NV12;
            p010 |= fourcc == VA_FOURCC_P010;
            p208 |= fourcc == VA_FOURCC_P208;
            p210 |= fourcc == VA_FOURCC_P210;
        }
    }
    CHECK(nv12 && p010 && p208 && p210);
    nv_decode_codec_caps low = drv->profiles.hardware.codecs[NV_DECODE_CODEC_H264];
    low.max_bit_depth = 8;
    count = 8;
    CHECK(!nv_va_h264_ops.surface_attributes(&low, attrs, &count));
    CHECK(count == 2);
    low.chroma = NV_DECODE_CHROMA_420;
    count = 8;
    CHECK(!nv_va_h264_ops.surface_attributes(&low, attrs, &count));
    CHECK(count == 1);
}

static void check_high10(nv_driver* drv, VASurfaceID target)
{
    nv_va_context ctx = { .config.desc.profile = VAProfileH264High10, .config.desc.bit_depth = 10,
                          .drv = drv, .codec = &nv_va_h264_ops, .width = 400, .height = 256 };
    ctx.state = calloc(1, ctx.codec->state_size);
    ctx.picture = calloc(1, ctx.codec->picture_size);
    CHECK(ctx.state && ctx.picture);
    nv_surface* surface = nv_va_surface_pool_get(&drv->surfaces, target);
    CHECK(surface && surface->fourcc == DRM_FORMAT_P010);
    nv_picture_h264* pic = (nv_picture_h264*)ctx.picture;
    VAPictureParameterBufferH264 params = {
        .picture_width_in_mbs_minus1 = 24, .picture_height_in_mbs_minus1 = 15,
        .seq_fields.bits = { .chroma_format_idc = 1, .frame_mbs_only_flag = 1 },
        .pic_fields.bits = { .reference_pic_flag = 1 },
        .CurrPic = { .picture_id = target },
        .num_ref_frames = 1,
        .bit_depth_luma_minus8 = 2, .bit_depth_chroma_minus8 = 2,
    };
    for (unsigned i = 0; i < NV_MAX_REFERENCES; ++i) {
        params.ReferenceFrames[i].flags = VA_PICTURE_H264_INVALID;
    }
    ctx.picture->target = surface;
    CHECK(!send_buffer(&ctx, VAPictureParameterBufferType, &params, sizeof params, 1));
    CHECK(pic->bit_depth == 10 && pic->intra_pic_flag && !pic->mbaff_stream);
    CHECK(pic->setup.pic_init_qp_minus26 == 0 && pic->setup.FrameHeightInMbs == 16);
    ctx.codec->release(&ctx, false);

    memset(ctx.picture, 0, ctx.codec->picture_size);
    ctx.picture->target = nv_va_surface_pool_get(&drv->surfaces, target);
    CHECK(ctx.picture->target);
    params.seq_fields.bits.frame_mbs_only_flag = 0;
    CHECK(send_buffer(&ctx, VAPictureParameterBufferType, &params, sizeof params, 1) == VA_STATUS_ERROR_UNIMPLEMENTED);
    ctx.codec->release(&ctx, false);
    surface_unref(ctx.picture->target);
    surface_unref(surface);
    free(ctx.picture);
    free(ctx.state);
}

static void check_high422_setup(void)
{
    nv_layout_params params = {
        .pitch_alignment = 64, .row_alignment = 32, .plane_alignment = 256, .allocation_alignment = 65536,
    };
    nv_picture_h264 pic = { .bit_depth = 10, .max_refs = 1 };
    nvdec_h264_pic_s p = { .PicWidthInMbs = 40, .FrameHeightInMbs = 23, .chroma_format_idc = 2 };
    p.pic_init_qp_minus26 = -3;
    p.chroma_qp_index_offset = -2;
    p.second_chroma_qp_index_offset = -2;
    p.entropy_coding_mode_flag = 1;
    p.deblocking_filter_control_present_flag = 1;
    p.transform_8x8_mode_flag = 1;
    nv_layout layout = {0};
    CHECK(nv_layout_build(&params, 640, 384, DRM_FORMAT_P210, &layout) == 0);
    uint8_t setup[NV_H264_NEW_SETUP_BYTES];
    nv_h264_new_build_setup(setup, &pic, &p, &layout, 8976);
    CHECK(setup[0x1c9] == 0x80 && setup[0x1ca] == 0);
    CHECK(setup[0x1ce] == 0x24);
    uint16_t pitch16 = 0;
    memcpy(&pitch16, setup + 0x1d0, sizeof pitch16);
    CHECK(pitch16 == 40);
    CHECK(setup[0x1d8] == 0xaa);
    CHECK(setup[0x1db] == 0x20);
    uint64_t syntax = 0;
    memcpy(&syntax, setup + 0x1de, sizeof syntax);
    CHECK(((syntax >> 36) & 0x7f) == 0x7d);

    /* 4:2:0 keeps the 6 * (bit_depth - 8) syntax adjustment. */
    pic.bit_depth = 10;
    p.chroma_format_idc = 1;
    CHECK(nv_layout_build(&params, 640, 384, DRM_FORMAT_P010, &layout) == 0);
    nv_h264_new_build_setup(setup, &pic, &p, &layout, 8976);
    CHECK(setup[0x1ce] == 0x1c);
    CHECK(setup[0x1db] == 0x10);
    memcpy(&syntax, setup + 0x1de, sizeof syntax);
    CHECK(((syntax >> 36) & 0x7f) == 0x71);
}

static void check_high422(nv_driver* drv, VASurfaceID nv16, VASurfaceID p210)
{
    for (unsigned depth = 8; depth <= 10; depth += 2) {
        VASurfaceID target = depth == 8 ? nv16 : p210;
        nv_va_context ctx = { .config.desc.profile = VAProfileH264High422,
                              .config.desc.bit_depth = 10,
                              .config.desc.chroma = NV_DECODE_CHROMA_422,
                              .drv = drv, .codec = &nv_va_h264_ops, .width = 400, .height = 256 };
        ctx.state = calloc(1, ctx.codec->state_size);
        ctx.picture = calloc(1, ctx.codec->picture_size);
        CHECK(ctx.state && ctx.picture);
        nv_surface* surface = nv_va_surface_pool_get(&drv->surfaces, target);
        CHECK(surface && surface->fourcc == (depth == 8 ? DRM_FORMAT_NV16 : DRM_FORMAT_P210));
        nv_picture_h264* pic = (nv_picture_h264*)ctx.picture;
        VAPictureParameterBufferH264 params = {
            .picture_width_in_mbs_minus1 = 24, .picture_height_in_mbs_minus1 = 15,
            .seq_fields.bits = { .chroma_format_idc = 2, .frame_mbs_only_flag = 1 },
            .pic_fields.bits = { .reference_pic_flag = 1 },
            .CurrPic = { .picture_id = target },
            .num_ref_frames = 1,
            .bit_depth_luma_minus8 = (uint8_t)(depth - 8),
            .bit_depth_chroma_minus8 = (uint8_t)(depth - 8),
        };
        for (unsigned i = 0; i < NV_MAX_REFERENCES; ++i) {
            params.ReferenceFrames[i].flags = VA_PICTURE_H264_INVALID;
        }
        ctx.picture->target = surface;
        CHECK(!ctx.codec->begin(&ctx));
        CHECK(!send_buffer(&ctx, VAPictureParameterBufferType, &params, sizeof params, 1));
        CHECK(pic->bit_depth == depth && pic->setup.chroma_format_idc == 2);
        CHECK(pic->intra_pic_flag && !pic->mbaff_stream);
        CHECK(pic->setup.pic_init_qp_minus26 == 0 && pic->setup.FrameHeightInMbs == 16);
        ctx.codec->release(&ctx, false);

        /* High 4:2:2 is progressive-only in this backend. */
        memset(ctx.picture, 0, ctx.codec->picture_size);
        ctx.picture->target = nv_va_surface_pool_get(&drv->surfaces, target);
        CHECK(ctx.picture->target);
        params.seq_fields.bits.frame_mbs_only_flag = 0;
        CHECK(send_buffer(&ctx, VAPictureParameterBufferType, &params, sizeof params, 1) == VA_STATUS_ERROR_UNIMPLEMENTED);
        params.seq_fields.bits.frame_mbs_only_flag = 1;
        params.bit_depth_luma_minus8 = 4;
        params.bit_depth_chroma_minus8 = 4;
        CHECK(send_buffer(&ctx, VAPictureParameterBufferType, &params, sizeof params, 1) == VA_STATUS_ERROR_UNIMPLEMENTED);
        ctx.codec->release(&ctx, false);
        surface_unref(ctx.picture->target);
        surface_unref(surface);
        free(ctx.picture);
        free(ctx.state);
    }
}

int main(void)
{
    CHECK(nv_h264_nvdec_ops.async_safe);
    CHECK(nv_h264_new_nvdec_ops.async_safe);
    CHECK(nv_h264_mspdec_ops.async_safe);
    check_workspace();
    check_state_finalize();
    static const uint32_t formats[] = {
        DRM_FORMAT_NV12, DRM_FORMAT_P010, DRM_FORMAT_NV16, DRM_FORMAT_P210,
    };
    rm_device dev = {0};
    dev.profile.surface_fourccs = formats;
    dev.profile.surface_fourcc_count = 4;
    nv_driver drv = { .rm = &dev };
    drv.profiles.hardware.codecs[NV_DECODE_CODEC_H264] = (nv_decode_codec_caps){
        .supported = true, .max_width = 4096, .max_height = 4096,
        .max_surface_width = 4096, .max_surface_height = 4096,
        .max_bit_depth = 10,
        .chroma = NV_DECODE_CHROMA_420 | NV_DECODE_CHROMA_422,
    };
    drv.profiles.frontend[NV_DECODE_CODEC_H264] = &nv_va_h264_ops;
    drv.profiles.backend[NV_DECODE_CODEC_H264] = &nv_h264_nvdec_ops;
    CHECK(nv_h264_new_nvdec_ops.codec == NV_DECODE_CODEC_H264);
    check_attributes(&drv);
    VASurfaceID ids[3], p010, nv16, p210;
    CHECK(!nv_va_surface_pool_init(&drv.surfaces, &drv));
    CHECK(!nv_va_surface_pool_create(&drv.surfaces, &drv,
                                     VA_RT_FORMAT_YUV420,
                                     448, 288, NULL, 0, 3, ids));
    CHECK(!nv_va_surface_pool_create(&drv.surfaces, &drv,
                                     VA_RT_FORMAT_YUV420_10,
                                     448, 288, NULL, 0, 1, &p010));
    CHECK(!nv_va_surface_pool_create(&drv.surfaces, &drv,
                                     VA_RT_FORMAT_YUV422,
                                     448, 288, NULL, 0, 1, &nv16));
    CHECK(!nv_va_surface_pool_create(&drv.surfaces, &drv,
                                     VA_RT_FORMAT_YUV422_10,
                                     448, 288, NULL, 0, 1, &p210));
    check_fields(&drv, ids[2]);
    check_high10(&drv, p010);
    check_high422_setup();
    check_high422(&drv, nv16, p210);
    nv_va_context ctx = { .config.desc.profile = VAProfileH264High, .config.desc.bit_depth = 8,
                          .drv = &drv, .codec = &nv_va_h264_ops, .width = 400, .height = 272 };
    ctx.picture = calloc(1, ctx.codec->picture_size);
    CHECK(ctx.picture);
    ctx.picture->target = nv_va_surface_pool_get(&drv.surfaces, ids[2]);
    CHECK(ctx.picture->target && !ctx.codec->begin(&ctx));
    VAPictureParameterBufferH264 params = {
        .picture_width_in_mbs_minus1 = 24, .picture_height_in_mbs_minus1 = 16,
        .seq_fields.bits = { .chroma_format_idc = 1, .frame_mbs_only_flag = 1 },
        .pic_fields.bits = { .entropy_coding_mode_flag = 1, .transform_8x8_mode_flag = 1 },
        .CurrPic = { .picture_id = ids[2], .TopFieldOrderCnt = 2, .BottomFieldOrderCnt = 2 },
        .num_ref_frames = 2, .bit_depth_luma_minus8 = 2, .bit_depth_chroma_minus8 = 2,
    };
    CHECK(send_buffer(&ctx, VAPictureParameterBufferType, &params, sizeof params, 1)
          == VA_STATUS_ERROR_INVALID_PARAMETER);
    params.bit_depth_luma_minus8 = 0;
    params.bit_depth_chroma_minus8 = 0;
    params.seq_fields.bits.frame_mbs_only_flag = 0;
    CHECK(send_buffer(&ctx, VAPictureParameterBufferType, &params, sizeof params, 1)
          == VA_STATUS_ERROR_INVALID_PARAMETER); /* odd interlaced MB height */
    params.seq_fields.bits.frame_mbs_only_flag = 1;
    for (unsigned i = 0; i < NV_MAX_REFERENCES; ++i) {
        params.ReferenceFrames[i].flags = VA_PICTURE_H264_INVALID;
    }
    params.ReferenceFrames[2] = (VAPictureH264){
        .picture_id = ids[1], .flags = VA_PICTURE_H264_SHORT_TERM_REFERENCE,
        .frame_idx = 1, .TopFieldOrderCnt = 4, .BottomFieldOrderCnt = 4,
    };
    params.ReferenceFrames[7] = (VAPictureH264){
        .picture_id = ids[0], .flags = VA_PICTURE_H264_LONG_TERM_REFERENCE,
    };
    VAIQMatrixBufferH264 iq = {0};
    iq.ScalingList4x4[2][9] = 15;
    iq.ScalingList8x8[1][15] = 17;
    CHECK(!send_buffer(&ctx, VAIQMatrixBufferType, &iq, sizeof iq, 1));
    CHECK(!send_buffer(&ctx, VAPictureParameterBufferType, &params, sizeof params, 1));
    nv_picture_h264 *pic = (nv_picture_h264 *)ctx.picture;
    CHECK(pic->base.coded.width == 400 && pic->base.coded.height == 272);
    CHECK(pic->base.refs[0] && pic->base.refs[1] && !pic->base.refs[2]);
    CHECK(pic->setup.dpb[0].FieldOrderCnt[0] == 4 && pic->setup.dpb[1].is_long_term);
    CHECK(pic->setup.WeightScale[2][2][1] == 15 && pic->setup.WeightScale8x8[1][1][7] == 17);
    uint8_t data[] = { 0xff, 0x01, 0x81, 0, 0, 0, 1, 0x01, 0x82 };
    VASliceParameterBufferH264 slices[] = {
        { .slice_data_offset = 1, .slice_data_size = 2, .slice_type = 1 },
        { .slice_data_offset = 3, .slice_data_size = 6, .slice_type = 1 },
    };
    CHECK(!send_buffer(&ctx, VASliceParameterBufferType, slices, sizeof *slices, 2));
    CHECK(ctx.codec->finish(&ctx) == VA_STATUS_ERROR_INVALID_PARAMETER);
    CHECK(!send_buffer(&ctx, VASliceDataBufferType, data, sizeof data, 1));
    CHECK(!ctx.codec->finish(&ctx));
    const uint8_t expected[10 + 16] = { 0, 0, 1, 1, 0x81, 0, 0, 1, 1, 0x82 };
    nv_bitstream *stream = &ctx.picture->stream;
    CHECK(pic->setup.stream_len == sizeof expected && pic->setup.slice_count == 2);
    CHECK(stream->offsets[0] == 0 && stream->offsets[1] == 5 && stream->offsets[2] == 10);
    CHECK(!memcmp(stream->data, expected, sizeof expected));
    ctx.codec->release(&ctx, false);
    surface_unref(ctx.picture->refs[0]);
    surface_unref(ctx.picture->refs[1]);
    surface_unref(ctx.picture->target);
    free(stream->data);
    free(stream->offsets);
    free(ctx.picture);
    nv_va_surface_pool_fini(&drv.surfaces);
    return 0;
}
