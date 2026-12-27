#include <drm_fourcc.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "decode/hevc.h"
#include "drm/fourcc.h"
#include "driver.h"
#include "fourcc.h"
#include "nvdec/hevc_nvdec.h"
#include "video/hevc.h"

#define CHECK(cond)                                                        \
   do {                                                                    \
      if (!(cond)) {                                                       \
         fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);   \
         exit(EXIT_FAILURE);                                               \
      }                                                                    \
   } while (0)

static VAStatus send_buffer(nv_va_context* ctx, VABufferType type, const void* data, unsigned size, unsigned count) {
   nv_va_buffer buffer = {.type = type, .data = (void*)data, .size = size, .count = count};
   return ctx->codec->process_buffer(ctx, &buffer);
}

static void destroy_picture(nv_va_context* ctx) {
   if (!ctx->picture) {
      return;
   }
   ctx->codec->release(ctx, false);
   for (unsigned i = 0; i < NV_MAX_REFERENCES; ++i) {
      surface_unref(ctx->picture->refs[i]);
   }
   surface_unref(ctx->picture->target);
   free(ctx->picture->stream.data);
   free(ctx->picture->stream.offsets);
   free(ctx->picture);
   ctx->picture = NULL;
}

static nv_va_context make_context(nv_driver* drv, VAProfile profile, unsigned depth, VASurfaceID target) {
   nv_va_context ctx = {
       .config.desc.profile = profile,
       .config.desc.codec = NV_DECODE_CODEC_HEVC,
       .config.desc.bit_depth = (uint8_t)depth,
       .drv = drv,
       .codec = &nv_va_hevc_ops,
       .width = 640,
       .height = 448,
   };
   ctx.picture = calloc(1, ctx.codec->picture_size);
   CHECK(ctx.picture);
   ctx.picture->target = nv_va_surface_pool_get(&drv->surfaces, target);
   CHECK(ctx.picture->target);
   return ctx;
}

static VAPictureParameterBufferHEVC base_params(VASurfaceID target, uint16_t width, uint16_t height) {
   VAPictureParameterBufferHEVC p = {
       .CurrPic = {.picture_id = target},
       .pic_width_in_luma_samples = width,
       .pic_height_in_luma_samples = height,
       .sps_max_dec_pic_buffering_minus1 = 2,
       .log2_diff_max_min_luma_coding_block_size = 3,
       .log2_diff_max_min_transform_block_size = 3,
       .num_ref_idx_l0_default_active_minus1 = 0,
       .num_ref_idx_l1_default_active_minus1 = 0,
       .log2_parallel_merge_level_minus2 = 0,
       .log2_max_pic_order_cnt_lsb_minus4 = 4,
   };
   for (unsigned i = 0; i < 15; ++i) {
      p.ReferenceFrames[i] = (VAPictureHEVC){.picture_id = VA_INVALID_ID, .flags = VA_PICTURE_HEVC_INVALID};
   }
   p.pic_fields.bits.chroma_format_idc = 1;
   p.slice_parsing_fields.bits.sample_adaptive_offset_enabled_flag = 1;
   p.slice_parsing_fields.bits.sps_temporal_mvp_enabled_flag = 1;
   p.slice_parsing_fields.bits.IdrPicFlag = 1;
   p.slice_parsing_fields.bits.RapPicFlag = 1;
   return p;
}

static VASliceParameterBufferHEVC slice_params(uint32_t type, uint32_t data_size) {
   return (VASliceParameterBufferHEVC){
       .slice_data_size = data_size,
       .slice_data_flag = VA_SLICE_DATA_FLAG_ALL,
       .LongSliceFlags.fields.slice_type = type,
       .LongSliceFlags.fields.LastSliceOfPic = 1,
   };
}

static void check_attributes(nv_driver* drv) {
   VASurfaceAttrib attrs[16];
   unsigned count = sizeof attrs / sizeof *attrs;
   CHECK(nv_va_hevc_ops.surface_attributes(&drv->profiles.hardware.codecs[NV_DECODE_CODEC_HEVC], attrs, &count) == VA_STATUS_SUCCESS);
   CHECK(count == 11);
   bool nv12 = false, p010 = false, p012 = false, p208 = false, p210 = false, p212 = false;
   bool yuv444 = false, q416 = false, nv24 = false, p410 = false, p412 = false;
   for (unsigned i = 0; i < count; ++i) {
      if (attrs[i].type == VASurfaceAttribPixelFormat) {
         uint32_t fourcc = (uint32_t)attrs[i].value.value.i;
         nv12 |= fourcc == VA_FOURCC_NV12;
         p010 |= fourcc == VA_FOURCC_P010;
         p012 |= fourcc == VA_FOURCC_P012;
         p208 |= fourcc == VA_FOURCC_P208;
         p210 |= fourcc == VA_FOURCC_P210;
         p212 |= fourcc == VA_FOURCC_P212;
         yuv444 |= fourcc == VA_FOURCC_444P;
         q416 |= fourcc == VA_FOURCC_Q416;
         nv24 |= fourcc == VA_FOURCC_NV24;
         p410 |= fourcc == VA_FOURCC_P410;
         p412 |= fourcc == VA_FOURCC_P412;
      }
   }
   CHECK(nv12 && p010 && p012 && p208 && p210 && p212 && yuv444 && q416 && nv24 && p410 && p412);
   nv_decode_codec_caps low = drv->profiles.hardware.codecs[NV_DECODE_CODEC_HEVC];
   low.max_bit_depth = 8;
   count = sizeof attrs / sizeof *attrs;
   CHECK(nv_va_hevc_ops.surface_attributes(&low, attrs, &count) == VA_STATUS_SUCCESS);
   CHECK(count == 4);
   low.chroma = NV_DECODE_CHROMA_420;
   count = sizeof attrs / sizeof *attrs;
   CHECK(nv_va_hevc_ops.surface_attributes(&low, attrs, &count) == VA_STATUS_SUCCESS);
   CHECK(count == 1);
   nv_decode_codec_caps full = drv->profiles.hardware.codecs[NV_DECODE_CODEC_HEVC];
   full.chroma = NV_DECODE_CHROMA_420;
   count = sizeof attrs / sizeof *attrs;
   CHECK(nv_va_hevc_ops.surface_attributes(&full, attrs, &count) == VA_STATUS_SUCCESS);
   CHECK(count == 3);
}

static void check_idr(nv_driver* drv, VASurfaceID target_id) {
   nv_va_context ctx = make_context(drv, VAProfileHEVCMain, 8, target_id);
   CHECK(ctx.codec->begin(&ctx) == VA_STATUS_SUCCESS);
   VAPictureParameterBufferHEVC params = base_params(target_id, 640, 360);
   params.pic_fields.bits.scaling_list_enabled_flag = 1;
   CHECK(send_buffer(&ctx, VAPictureParameterBufferType, &params, sizeof params, 1) == VA_STATUS_SUCCESS);
   CHECK(send_buffer(&ctx, VAPictureParameterBufferType, &params, sizeof params, 1) == VA_STATUS_ERROR_INVALID_PARAMETER);

   VAIQMatrixBufferHEVC iq;
   for (unsigned i = 0; i < sizeof iq; ++i) {
      ((uint8_t*)&iq)[i] = (uint8_t)(0x30 + i);
   }
   for (unsigned i = 0; i < 6; ++i) {
      iq.ScalingListDC16x16[i] = (uint8_t)(0x11 + i);
   }
   iq.ScalingListDC32x32[0] = 0x21;
   iq.ScalingListDC32x32[1] = 0x22;
   CHECK(send_buffer(&ctx, VAIQMatrixBufferType, &iq, sizeof iq, 1) == VA_STATUS_SUCCESS);
   CHECK(send_buffer(&ctx, VAIQMatrixBufferType, &iq, sizeof iq, 1) == VA_STATUS_ERROR_INVALID_BUFFER);

   uint8_t data[] = {0, 0, 0, 1, 0x28, 0x01, 0x80};
   VASliceParameterBufferHEVC slice = slice_params(2, sizeof data);
   CHECK(send_buffer(&ctx, VASliceParameterBufferType, &slice, sizeof slice, 1) == VA_STATUS_SUCCESS);
   CHECK(send_buffer(&ctx, VASliceDataBufferType, data, sizeof data, 1) == VA_STATUS_SUCCESS);
   CHECK(send_buffer(&ctx, VASliceDataBufferType, data, sizeof data, 1) == VA_STATUS_ERROR_INVALID_PARAMETER);
   CHECK(ctx.codec->finish(&ctx) == VA_STATUS_SUCCESS);

   nv_picture_hevc* pic = (nv_picture_hevc*)ctx.picture;
   nvdec_hevc_pic_s* p = &pic->setup;
   CHECK(ctx.picture->coded.width == 640 && ctx.picture->coded.height == 360);
   CHECK(pic->bit_depth == 8 && pic->chroma_format_idc == 1);
   CHECK(pic->tile_width_ctbs == 10 && pic->tile_height_ctbs == 6);
   CHECK(p->pic_width_in_luma_samples == 640 && p->pic_height_in_luma_samples == 360);
   CHECK(p->bit_depth_luma == 8 && p->bit_depth_chroma == 8);
   CHECK(p->log2_min_luma_coding_block_size == 3 && p->log2_max_luma_coding_block_size == 6);
   CHECK(p->log2_min_transform_block_size == 2 && p->log2_max_transform_block_size == 5);
   CHECK(p->init_qp == 26 && p->scalingListEnable == 1);
   CHECK(p->IDR_picture_flag == 1 && p->RAP_picture_flag == 1 && pic->is_reference);
   CHECK(p->sw_hdr_skip_length == 0 && p->num_bits_short_term_ref_pics_in_slice == 0);
   CHECK(p->stream_len == 6);
   const uint8_t expected[] = {0, 0, 1, 0x28, 0x01, 0x80};
   CHECK(ctx.picture->stream.size == sizeof expected && !memcmp(ctx.picture->stream.data, expected, sizeof expected));
   CHECK(ctx.picture->stream.count == 1 && ctx.picture->stream.offsets[0] == 0 && ctx.picture->stream.offsets[1] == 6);
   CHECK(pic->have_scaling && pic->scaling[0] == 0x11 && pic->scaling[5] == 0x16 && pic->scaling[6] == 0x21 && pic->scaling[7] == 0x22);
   for (unsigned i = 8; i < 16; ++i) {
      CHECK(pic->scaling[i] == 0);
   }
   CHECK(!memcmp(pic->scaling + 16, iq.ScalingList4x4, sizeof iq.ScalingList4x4));
   CHECK(!memcmp(pic->scaling + 16 + 96, iq.ScalingList8x8, sizeof iq.ScalingList8x8));
   CHECK(!memcmp(pic->scaling + 16 + 96 + 384, iq.ScalingList16x16, sizeof iq.ScalingList16x16));
   CHECK(!memcmp(pic->scaling + 16 + 96 + 384 + 384, iq.ScalingList32x32, sizeof iq.ScalingList32x32));
   destroy_picture(&ctx);

   /* A scaling-list SPS requires the IQ matrix. */
   ctx = make_context(drv, VAProfileHEVCMain, 8, target_id);
   params = base_params(target_id, 640, 360);
   params.pic_fields.bits.scaling_list_enabled_flag = 1;
   CHECK(send_buffer(&ctx, VAPictureParameterBufferType, &params, sizeof params, 1) == VA_STATUS_SUCCESS);
   CHECK(send_buffer(&ctx, VASliceParameterBufferType, &slice, sizeof slice, 1) == VA_STATUS_SUCCESS);
   CHECK(send_buffer(&ctx, VASliceDataBufferType, data, sizeof data, 1) == VA_STATUS_SUCCESS);
   CHECK(ctx.codec->finish(&ctx) == VA_STATUS_ERROR_INVALID_PARAMETER);
   destroy_picture(&ctx);
}

static void check_picture_and_refs(nv_driver* drv, VASurfaceID* ids, VASurfaceID p010, VASurfaceID p012, VASurfaceID nv16, VASurfaceID p210,
                                  VASurfaceID p212) {
   nv_va_context ctx = make_context(drv, VAProfileHEVCMain, 8, ids[3]);
   CHECK(ctx.codec->begin(&ctx) == VA_STATUS_SUCCESS);
   VAPictureParameterBufferHEVC params = base_params(ids[3], 640, 360);
   params.CurrPic.pic_order_cnt = 2;
   params.ReferenceFrames[0] = (VAPictureHEVC){
       .picture_id = ids[0],
       .flags = VA_PICTURE_HEVC_RPS_ST_CURR_BEFORE,
       .pic_order_cnt = 0,
   };
   params.ReferenceFrames[2] = (VAPictureHEVC){
       .picture_id = ids[1],
       .flags = VA_PICTURE_HEVC_RPS_ST_CURR_BEFORE,
       .pic_order_cnt = 1,
   };
   params.st_rps_bits = 6;
   params.slice_parsing_fields.bits.IdrPicFlag = 0;
   params.slice_parsing_fields.bits.RapPicFlag = 0;
   params.pic_fields.bits.cu_qp_delta_enabled_flag = 1;
   params.diff_cu_qp_delta_depth = 1;
   CHECK(send_buffer(&ctx, VAPictureParameterBufferType, &params, sizeof params, 1) == VA_STATUS_SUCCESS);

   nv_picture_hevc* pic = (nv_picture_hevc*)ctx.picture;
   CHECK(pic->ref_count == 2);
   CHECK(pic->va_ref_to_ref[0] == 0 && pic->va_ref_to_ref[2] == 1 && pic->va_ref_to_ref[1] == -1);
   CHECK(ctx.picture->refs[0] && ctx.picture->refs[1] && !ctx.picture->refs[2]);
   CHECK(pic->ref_poc[0] == 0 && pic->ref_poc[1] == 1 && pic->curr_poc == 2);

   /* Non-IDR P slice with two independent slice buffers. */
   uint8_t nal1[] = {0, 0, 1, 0x02, 0x01, 0xaa, 0xbb};
   uint8_t nal2[] = {0x02, 0x01, 0xcc, 0xdd};
   VASliceParameterBufferHEVC slice = slice_params(1, sizeof nal1);
   slice.num_ref_idx_l0_active_minus1 = 1;
   memset(slice.RefPicList, 0xff, sizeof slice.RefPicList);
   slice.RefPicList[0][0] = 2;
   slice.RefPicList[0][1] = 0;
   slice.LongSliceFlags.fields.LastSliceOfPic = 0;
   CHECK(send_buffer(&ctx, VASliceParameterBufferType, &slice, sizeof slice, 1) == VA_STATUS_SUCCESS);
   CHECK(send_buffer(&ctx, VASliceDataBufferType, nal1, sizeof nal1, 1) == VA_STATUS_SUCCESS);
   slice = slice_params(1, sizeof nal2);
   slice.num_ref_idx_l0_active_minus1 = 0;
   slice.RefPicList[0][0] = 2;
   slice.slice_data_offset = 0;
   CHECK(send_buffer(&ctx, VASliceParameterBufferType, &slice, sizeof slice, 1) == VA_STATUS_SUCCESS);
   CHECK(send_buffer(&ctx, VASliceDataBufferType, nal2, sizeof nal2, 1) == VA_STATUS_SUCCESS);
   CHECK(ctx.codec->finish(&ctx) == VA_STATUS_SUCCESS);

   nvdec_hevc_pic_s* p = &pic->setup;
   CHECK(pic->is_reference);
   CHECK(p->IDR_picture_flag == 0 && p->RAP_picture_flag == 0);
   CHECK(p->sw_hdr_skip_length == 4 + 4 + 1 + 6);
   CHECK(p->num_bits_short_term_ref_pics_in_slice == 6);
   CHECK(p->num_delta_pocs_of_rps_idx == 0);
   CHECK(pic->active_l0 == 2 && pic->ref_list0[0] == 1 && pic->ref_list0[1] == 0);
   CHECK(pic->active_l1 == 0);
   CHECK(ctx.picture->stream.count == 2);
   const uint8_t expected[] = {0, 0, 1, 0x02, 0x01, 0xaa, 0xbb, 0, 0, 1, 0x02, 0x01, 0xcc, 0xdd};
   CHECK(ctx.picture->stream.size == sizeof expected);
   CHECK(!memcmp(ctx.picture->stream.data, expected, sizeof expected));
   destroy_picture(&ctx);

   /* Non-reference TRAIL_N NAL and a single past reference. */
   ctx = make_context(drv, VAProfileHEVCMain, 8, ids[3]);
   params = base_params(ids[3], 640, 360);
   params.CurrPic.pic_order_cnt = 1;
   params.ReferenceFrames[0] = (VAPictureHEVC){
       .picture_id = ids[0],
       .flags = VA_PICTURE_HEVC_RPS_ST_CURR_BEFORE,
       .pic_order_cnt = 0,
   };
   params.slice_parsing_fields.bits.IdrPicFlag = 0;
   params.slice_parsing_fields.bits.RapPicFlag = 0;
   params.num_short_term_ref_pic_sets = 3;
   CHECK(send_buffer(&ctx, VAPictureParameterBufferType, &params, sizeof params, 1) == VA_STATUS_SUCCESS);
   uint8_t trailn[] = {0x00, 0x01, 0x55};
   slice = slice_params(1, sizeof trailn);
   slice.RefPicList[0][0] = 0;
   CHECK(send_buffer(&ctx, VASliceParameterBufferType, &slice, sizeof slice, 1) == VA_STATUS_SUCCESS);
   CHECK(send_buffer(&ctx, VASliceDataBufferType, trailn, sizeof trailn, 1) == VA_STATUS_SUCCESS);
   CHECK(ctx.codec->finish(&ctx) == VA_STATUS_SUCCESS);
   pic = (nv_picture_hevc*)ctx.picture;
   p = &pic->setup;
   CHECK(!pic->is_reference);
   CHECK(p->sw_hdr_skip_length == 4 + 4 + 1 + 2);
   CHECK(p->num_bits_short_term_ref_pics_in_slice == 0);
   CHECK(p->IDR_picture_flag == 0 && p->RAP_picture_flag == 0);
   destroy_picture(&ctx);

   /* Reject interlaced and long-term syntax in the initial scope. */
   ctx = make_context(drv, VAProfileHEVCMain, 8, ids[3]);
   params = base_params(ids[3], 640, 360);
   params.CurrPic.flags = VA_PICTURE_HEVC_FIELD_PIC;
   CHECK(send_buffer(&ctx, VAPictureParameterBufferType, &params, sizeof params, 1) == VA_STATUS_ERROR_UNIMPLEMENTED);
   destroy_picture(&ctx);
   ctx = make_context(drv, VAProfileHEVCMain, 8, ids[3]);
   params = base_params(ids[3], 640, 360);
   params.slice_parsing_fields.bits.long_term_ref_pics_present_flag = 1;
   CHECK(send_buffer(&ctx, VAPictureParameterBufferType, &params, sizeof params, 1) == VA_STATUS_ERROR_UNIMPLEMENTED);
   destroy_picture(&ctx);

   /* High-bit-depth surfaces and the range-extension picture buffer. */
   for (unsigned depth = 10; depth <= 12; depth += 2) {
      VAProfile profile = depth == 10 ? VAProfileHEVCMain10 : VAProfileHEVCMain12;
      VASurfaceID target = depth == 10 ? p010 : p012;
      ctx = make_context(drv, profile, depth, target);
      CHECK(ctx.codec->begin(&ctx) == VA_STATUS_SUCCESS);
      VAPictureParameterBufferHEVCExtension ext = {0};
      ext.base = base_params(target, 640, 360);
      ext.base.bit_depth_luma_minus8 = (uint8_t)(depth - 8);
      ext.base.bit_depth_chroma_minus8 = (uint8_t)(depth - 8);
      ext.rext.range_extension_pic_fields.bits.high_precision_offsets_enabled_flag = 1;
      ext.rext.log2_sao_offset_scale_luma = 1;
      CHECK(send_buffer(&ctx, VAPictureParameterBufferType, &ext, sizeof ext, 1) == VA_STATUS_SUCCESS);
      nvdec_hevc_pic_s* hp = &((nv_picture_hevc*)ctx.picture)->setup;
      CHECK(hp->bit_depth_luma == depth && hp->bit_depth_chroma == depth);
      CHECK(hp->chroma_format_idc == 1);
      CHECK(hp->init_qp == 26 + 6 * (int)(depth - 8));
      CHECK(hp->v1.hevc_main10_444_ext.highPrecisionOffsetsEnableFlag == 1);
      CHECK(hp->v1.hevc_main10_444_ext.log2SaoOffsetScaleLuma == 1);
      VASliceParameterBufferHEVCExtension sext = {0};
      uint8_t idr[] = {0x28, 0x01, 0x80};
      sext.base = slice_params(2, sizeof idr);
      CHECK(send_buffer(&ctx, VASliceParameterBufferType, &sext, sizeof sext, 1) == VA_STATUS_SUCCESS);
      CHECK(send_buffer(&ctx, VASliceDataBufferType, idr, sizeof idr, 1) == VA_STATUS_SUCCESS);
      CHECK(ctx.codec->finish(&ctx) == VA_STATUS_SUCCESS);
      destroy_picture(&ctx);
   }

   /* 4:2:2 surfaces accept 8, 10 and 12-bit pictures and reject mismatches. */
   const VASurfaceID targets[] = {nv16, p210, p212};
   for (unsigned depth = 8; depth <= 12; depth += 2) {
      VAProfile profile = depth == 8 ? VAProfileHEVCMain422_10 : depth == 10 ? VAProfileHEVCMain422_10 : VAProfileHEVCMain422_12;
      VASurfaceID target = targets[(depth - 8) / 2];
      ctx = make_context(drv, profile, depth, target);
      CHECK(ctx.codec->begin(&ctx) == VA_STATUS_SUCCESS);
      VAPictureParameterBufferHEVCExtension ext = {0};
      ext.base = base_params(target, 640, 360);
      ext.base.pic_fields.bits.chroma_format_idc = 2;
      ext.base.bit_depth_luma_minus8 = (uint8_t)(depth - 8);
      ext.base.bit_depth_chroma_minus8 = (uint8_t)(depth - 8);
      if (depth > 8) {
         ext.rext.range_extension_pic_fields.bits.high_precision_offsets_enabled_flag = 1;
         ext.rext.log2_sao_offset_scale_chroma = 1;
         CHECK(send_buffer(&ctx, VAPictureParameterBufferType, &ext, sizeof ext, 1) == VA_STATUS_SUCCESS);
      } else {
         CHECK(send_buffer(&ctx, VAPictureParameterBufferType, &ext.base, sizeof ext.base, 1) == VA_STATUS_SUCCESS);
      }
      nv_picture_hevc* p422 = (nv_picture_hevc*)ctx.picture;
      CHECK(p422->chroma_format_idc == 2 && p422->bit_depth == depth);
      CHECK(p422->setup.chroma_format_idc == 2);
      CHECK(p422->setup.bit_depth_luma == depth && p422->setup.bit_depth_chroma == depth);
      CHECK(p422->setup.init_qp == 26 + 6 * (int)(depth - 8));
      if (depth > 8) {
         CHECK(p422->setup.v1.hevc_main10_444_ext.highPrecisionOffsetsEnableFlag == 1);
         CHECK(p422->setup.v1.hevc_main10_444_ext.log2SaoOffsetScaleChroma == 1);
      }
      VASliceParameterBufferHEVCExtension sext422 = {0};
      uint8_t idr422[] = {0x28, 0x01, 0x80};
      sext422.base = slice_params(2, sizeof idr422);
      CHECK(send_buffer(&ctx, VASliceParameterBufferType, &sext422, sizeof sext422, 1) == VA_STATUS_SUCCESS);
      CHECK(send_buffer(&ctx, VASliceDataBufferType, idr422, sizeof idr422, 1) == VA_STATUS_SUCCESS);
      CHECK(ctx.codec->finish(&ctx) == VA_STATUS_SUCCESS);
      destroy_picture(&ctx);
   }
   ctx = make_context(drv, VAProfileHEVCMain422_10, 10, nv16);
   VAPictureParameterBufferHEVCExtension mismatch = {0};
   mismatch.base = base_params(nv16, 640, 360);
   mismatch.base.pic_fields.bits.chroma_format_idc = 2;
   mismatch.base.bit_depth_luma_minus8 = 2;
   mismatch.base.bit_depth_chroma_minus8 = 2;
   CHECK(send_buffer(&ctx, VAPictureParameterBufferType, &mismatch, sizeof mismatch, 1) == VA_STATUS_ERROR_INVALID_SURFACE);
   destroy_picture(&ctx);
   ctx = make_context(drv, VAProfileHEVCMain422_10, 10, p210);
   mismatch.base.pic_fields.bits.chroma_format_idc = 0;
   CHECK(send_buffer(&ctx, VAPictureParameterBufferType, &mismatch, sizeof mismatch, 1) == VA_STATUS_ERROR_UNIMPLEMENTED);
   destroy_picture(&ctx);

   /* Surface format must match the picture bit depth. */
   ctx = make_context(drv, VAProfileHEVCMain, 8, p010);
   params = base_params(p010, 640, 360);
   CHECK(send_buffer(&ctx, VAPictureParameterBufferType, &params, sizeof params, 1) == VA_STATUS_ERROR_INVALID_SURFACE);
   destroy_picture(&ctx);
}

static void check_444(nv_driver* drv, VASurfaceID yuv444, VASurfaceID s416_10, VASurfaceID s416_12,
                      VASurfaceID nv24, VASurfaceID p410, VASurfaceID p412) {
   const VASurfaceID planar[] = {yuv444, s416_10, s416_12};
   const VASurfaceID semiplanar[] = {nv24, p410, p412};
   const VAProfile profiles[] = {VAProfileHEVCMain444, VAProfileHEVCMain444_10, VAProfileHEVCMain444_12};
   for (unsigned which = 0; which < 2; ++which) {
      for (unsigned depth = 8; depth <= 12; depth += 2) {
         unsigned index = depth == 8 ? 0 : depth == 10 ? 1 : 2;
         VASurfaceID target = which ? semiplanar[index] : planar[index];
         nv_va_context ctx = make_context(drv, profiles[index], depth, target);
         CHECK(ctx.codec->begin(&ctx) == VA_STATUS_SUCCESS);
         VAPictureParameterBufferHEVCExtension ext = {0};
         ext.base = base_params(target, 640, 360);
         ext.base.pic_fields.bits.chroma_format_idc = 3;
         ext.base.bit_depth_luma_minus8 = (uint8_t)(depth - 8);
         ext.base.bit_depth_chroma_minus8 = (uint8_t)(depth - 8);
         if (depth > 8) {
            ext.rext.range_extension_pic_fields.bits.high_precision_offsets_enabled_flag = 1;
            ext.rext.log2_sao_offset_scale_chroma = 1;
         }
         CHECK(send_buffer(&ctx, VAPictureParameterBufferType, &ext, sizeof ext, 1) == VA_STATUS_SUCCESS);
         nv_picture_hevc* pic = (nv_picture_hevc*)ctx.picture;
         CHECK(pic->chroma_format_idc == 3 && pic->bit_depth == depth);
         CHECK(pic->setup.chroma_format_idc == 3);
         CHECK(pic->setup.bit_depth_luma == depth && pic->setup.bit_depth_chroma == depth);
         CHECK(pic->setup.init_qp == 26 + 6 * (int)(depth - 8));
         if (depth > 8) {
            CHECK(pic->setup.v1.hevc_main10_444_ext.highPrecisionOffsetsEnableFlag == 1);
            CHECK(pic->setup.v1.hevc_main10_444_ext.log2SaoOffsetScaleChroma == 1);
         }
         VASliceParameterBufferHEVCExtension slice = {0};
         uint8_t idr[] = {0x28, 0x01, 0x80};
         slice.base = slice_params(2, sizeof idr);
         CHECK(send_buffer(&ctx, VASliceParameterBufferType, &slice, sizeof slice, 1) == VA_STATUS_SUCCESS);
         CHECK(send_buffer(&ctx, VASliceDataBufferType, idr, sizeof idr, 1) == VA_STATUS_SUCCESS);
         CHECK(ctx.codec->finish(&ctx) == VA_STATUS_SUCCESS);
         destroy_picture(&ctx);
      }
   }

   /* Planar and semiplanar 4:4:4 references are both accepted. */
   nv_va_context ctx = make_context(drv, VAProfileHEVCMain444_10, 10, p410);
   VAPictureParameterBufferHEVCExtension ext = {0};
   ext.base = base_params(p410, 640, 360);
   ext.base.pic_fields.bits.chroma_format_idc = 3;
   ext.base.bit_depth_luma_minus8 = 2;
   ext.base.bit_depth_chroma_minus8 = 2;
   ext.base.ReferenceFrames[0] = (VAPictureHEVC){.picture_id = s416_10, .pic_order_cnt = 0};
   CHECK(send_buffer(&ctx, VAPictureParameterBufferType, &ext, sizeof ext, 1) == VA_STATUS_SUCCESS);
   destroy_picture(&ctx);
   ctx = make_context(drv, VAProfileHEVCMain444, 8, yuv444);
   ext = (VAPictureParameterBufferHEVCExtension){0};
   ext.base = base_params(yuv444, 640, 360);
   ext.base.pic_fields.bits.chroma_format_idc = 3;
   ext.base.ReferenceFrames[0] = (VAPictureHEVC){.picture_id = nv24, .pic_order_cnt = 0};
   CHECK(send_buffer(&ctx, VAPictureParameterBufferType, &ext, sizeof ext, 1) == VA_STATUS_SUCCESS);
   destroy_picture(&ctx);

   /* Separate colour planes and mismatched surface formats are rejected. */
   ctx = make_context(drv, VAProfileHEVCMain444_10, 10, s416_10);
   ext = (VAPictureParameterBufferHEVCExtension){0};
   ext.base = base_params(s416_10, 640, 360);
   ext.base.pic_fields.bits.chroma_format_idc = 3;
   ext.base.bit_depth_luma_minus8 = 2;
   ext.base.bit_depth_chroma_minus8 = 2;
   ext.base.pic_fields.bits.separate_colour_plane_flag = 1;
   CHECK(send_buffer(&ctx, VAPictureParameterBufferType, &ext, sizeof ext, 1) == VA_STATUS_ERROR_UNIMPLEMENTED);
   destroy_picture(&ctx);

   ctx = make_context(drv, VAProfileHEVCMain444_10, 10, yuv444);
   ext = (VAPictureParameterBufferHEVCExtension){0};
   ext.base = base_params(yuv444, 640, 360);
   ext.base.pic_fields.bits.chroma_format_idc = 3;
   ext.base.bit_depth_luma_minus8 = 2;
   ext.base.bit_depth_chroma_minus8 = 2;
   CHECK(send_buffer(&ctx, VAPictureParameterBufferType, &ext, sizeof ext, 1) == VA_STATUS_ERROR_INVALID_SURFACE);
   destroy_picture(&ctx);

   ctx = make_context(drv, VAProfileHEVCMain444_12, 12, p410);
   ext = (VAPictureParameterBufferHEVCExtension){0};
   ext.base = base_params(p410, 640, 360);
   ext.base.pic_fields.bits.chroma_format_idc = 3;
   ext.base.bit_depth_luma_minus8 = 4;
   ext.base.bit_depth_chroma_minus8 = 4;
   CHECK(send_buffer(&ctx, VAPictureParameterBufferType, &ext, sizeof ext, 1) == VA_STATUS_ERROR_INVALID_SURFACE);
   destroy_picture(&ctx);
   ctx = make_context(drv, VAProfileHEVCMain444_10, 10, p412);
   ext = (VAPictureParameterBufferHEVCExtension){0};
   ext.base = base_params(p412, 640, 360);
   ext.base.pic_fields.bits.chroma_format_idc = 3;
   ext.base.bit_depth_luma_minus8 = 2;
   ext.base.bit_depth_chroma_minus8 = 2;
   CHECK(send_buffer(&ctx, VAPictureParameterBufferType, &ext, sizeof ext, 1) == VA_STATUS_ERROR_INVALID_SURFACE);
   destroy_picture(&ctx);
}

int main(void) {
   static const uint32_t formats[] = {
       DRM_FORMAT_NV12, DRM_FORMAT_P010, DRM_FORMAT_P012, DRM_FORMAT_NV16, DRM_FORMAT_P210, DRM_FORMAT_P212,
       DRM_FORMAT_YUV444, DRM_FORMAT_S416, DRM_FORMAT_NV24, DRM_FORMAT_P410, DRM_FORMAT_P412,
   };
   rm_device dev = {0};
   dev.profile.surface_fourccs = formats;
   dev.profile.surface_fourcc_count = sizeof formats / sizeof *formats;
   dev.profile.max_surface_width = 8192;
   dev.profile.max_surface_height = 8192;
   nv_driver drv = {.rm = &dev};
   drv.profiles.hardware.codecs[NV_DECODE_CODEC_HEVC] = (nv_decode_codec_caps){
       .supported = true,
       .max_width = 8192,
       .max_height = 8192,
       .max_surface_width = 8192,
       .max_surface_height = 8192,
       .max_bit_depth = 12,
       .chroma = NV_DECODE_CHROMA_420 | NV_DECODE_CHROMA_422 | NV_DECODE_CHROMA_444,
   };
   drv.profiles.frontend[NV_DECODE_CODEC_HEVC] = &nv_va_hevc_ops;
   drv.profiles.backend[NV_DECODE_CODEC_HEVC] = &nv_hevc_nvdec_ops;
   CHECK(nv_hevc_nvdec_ops.codec == NV_DECODE_CODEC_HEVC && nv_hevc_nvdec_ops.async_safe);
   check_attributes(&drv);

   VASurfaceID ids[4], p010, p012, nv16, p210, p212, yuv444, s416_10, s416_12, nv24, p410, p412;
   VASurfaceAttrib pixel;
   CHECK(!nv_va_surface_pool_init(&drv.surfaces, &drv));
   CHECK(!nv_va_surface_pool_create(&drv.surfaces, &drv, VA_RT_FORMAT_YUV420, 640, 448, NULL, 0, 4, ids));
   CHECK(!nv_va_surface_pool_create(&drv.surfaces, &drv, VA_RT_FORMAT_YUV420_10, 640, 448, NULL, 0, 1, &p010));
   CHECK(!nv_va_surface_pool_create(&drv.surfaces, &drv, VA_RT_FORMAT_YUV420_12, 640, 448, NULL, 0, 1, &p012));
   CHECK(!nv_va_surface_pool_create(&drv.surfaces, &drv, VA_RT_FORMAT_YUV422, 640, 448, NULL, 0, 1, &nv16));
   CHECK(!nv_va_surface_pool_create(&drv.surfaces, &drv, VA_RT_FORMAT_YUV422_10, 640, 448, NULL, 0, 1, &p210));
   CHECK(!nv_va_surface_pool_create(&drv.surfaces, &drv, VA_RT_FORMAT_YUV422_12, 640, 448, NULL, 0, 1, &p212));
   CHECK(!nv_va_surface_pool_create(&drv.surfaces, &drv, VA_RT_FORMAT_YUV444, 640, 448, NULL, 0, 1, &yuv444));
   CHECK(!nv_va_surface_pool_create(&drv.surfaces, &drv, VA_RT_FORMAT_YUV444_10, 640, 448, NULL, 0, 1, &s416_10));
   CHECK(!nv_va_surface_pool_create(&drv.surfaces, &drv, VA_RT_FORMAT_YUV444_12, 640, 448, NULL, 0, 1, &s416_12));
   pixel = (VASurfaceAttrib){VASurfaceAttribPixelFormat, 0, {VAGenericValueTypeInteger, {.i = (int)VA_FOURCC_NV24}}};
   CHECK(!nv_va_surface_pool_create(&drv.surfaces, &drv, VA_RT_FORMAT_YUV444, 640, 448, &pixel, 1, 1, &nv24));
   pixel.value.value.i = (int)VA_FOURCC_P410;
   CHECK(!nv_va_surface_pool_create(&drv.surfaces, &drv, VA_RT_FORMAT_YUV444_10, 640, 448, &pixel, 1, 1, &p410));
   pixel.value.value.i = (int)VA_FOURCC_P412;
   CHECK(!nv_va_surface_pool_create(&drv.surfaces, &drv, VA_RT_FORMAT_YUV444_12, 640, 448, &pixel, 1, 1, &p412));

   check_idr(&drv, ids[3]);
   check_picture_and_refs(&drv, ids, p010, p012, nv16, p210, p212);
   check_444(&drv, yuv444, s416_10, s416_12, nv24, p410, p412);

   nv_va_surface_pool_fini(&drv.surfaces);
   return 0;
}
