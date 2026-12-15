#include "codec.h"
#include "kepler_video.h"
#include "dmabuf.h"
#include "dmabuf_display.h"
#include <classes/video/nvdec_drv.h>

#define GST_USE_UNSTABLE_API
#include <gst/codecparsers/gsth264parser.h>

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

enum {
    H_SCRATCH = 0x70, H_SURFACE, SURFACES = 2,
    SURFACE_BYTES = 0x60000,
    SETUP = 0, SLICES = 0x300, STATUS = 0x400,
    HISTORY = 0x1000, MBHIST = 0x9000, COLOC = 0x20000,
    STREAM = 0x200000, SCRATCH_BYTES = 0x300000,
    /* Scratch sizes from the CFB0 trace for 40 × 23 macroblocks. */
    HIST_UNITS = 0x78, MBHIST_BYTES = 0x1100,
};

struct h264_run {
    struct channel *channel;
    struct kepler_video kepler;
    struct decode_result *result;
    struct dmabuf_display *display;
    FILE *expected;
    rm_mapping scratch;
    uint64_t scratch_va, surface_va[SURFACES];
    unsigned last_slot, last_frame_num, frame_num_offset;
    bool have_reference;
};

_Static_assert(sizeof(nvdec_h264_pic_s) <= SLICES, "H.264 setup overlaps slice offsets");

static int submit_picture(struct h264_run *run, unsigned fence)
{
    uint64_t scratch = run->scratch_va;
    if (((scratch + SCRATCH_BYTES - 1) | run->surface_va[0] | run->surface_va[1]) >> 40)
        return -EOVERFLOW;
    enum {
        CONTROL = DRF_DEF(C9B0, _SET_CONTROL_PARAMS, _CODEC_TYPE, _H264) |
                  DRF_NUM(C9B0, _SET_CONTROL_PARAMS, _GPTIMER_ON, 1) |
                  DRF_NUM(C9B0, _SET_CONTROL_PARAMS, _ERR_CONCEAL_ON, 1) |
                  DRF_NUM(C9B0, _SET_CONTROL_PARAMS, _MBTIMER_ON, 1),
    };
#define WORD(method, value) PB_INC(SUBCH_NVDEC, NVC9B0_##method, 1), (value)
    const uint32_t words[] = {
        WORD(SET_APPLICATION_ID, NVC9B0_SET_APPLICATION_ID_ID_H264),
        WORD(SET_WATCHDOG_TIMER, 0x0effffff), /* Observed in the CFB0 H.264 trace. */
        WORD(SET_CONTROL_PARAMS, CONTROL),
        WORD(SET_DRV_PIC_SETUP_OFFSET, (scratch + SETUP) >> 8),
        WORD(SET_IN_BUF_BASE_OFFSET, (scratch + STREAM) >> 8),
        WORD(SET_PICTURE_INDEX, fence),
        WORD(SET_SLICE_OFFSETS_BUF_OFFSET, (scratch + SLICES) >> 8),
        WORD(SET_COLOC_DATA_OFFSET, (scratch + COLOC) >> 8),
        WORD(SET_HISTORY_OFFSET, (scratch + HISTORY) >> 8),
        WORD(H264_SET_MBHIST_BUF_OFFSET, (scratch + MBHIST) >> 8),
        WORD(SET_NVDEC_STATUS_OFFSET, (scratch + STATUS) >> 8),
        /* The H.264 descriptor contains offsets relative to each plane's base. */
        PB_INC(SUBCH_NVDEC, NVC9B0_SET_PICTURE_LUMA_OFFSET0, SURFACES),
        run->surface_va[0] >> 8, run->surface_va[1] >> 8,
        PB_INC(SUBCH_NVDEC, NVC9B0_SET_PICTURE_CHROMA_OFFSET0, SURFACES),
        run->surface_va[0] >> 8, run->surface_va[1] >> 8,
        WORD(EXECUTE, DRF_DEF(C9B0, _EXECUTE, _NOTIFY, _DISABLE)),
    };
#undef WORD
    _Static_assert(sizeof words <= PB_PICTURE_BYTES, "H.264 command slot");
    return channel_submit_picture(run->channel, words, sizeof words / sizeof *words, fence);
}

static int decode_slice(struct h264_run *run, GstH264NalParser *parser, GstH264NalUnit *nal)
{
    GstH264SliceHdr slice = {0};
    if (gst_h264_parser_parse_slice_hdr(parser, nal, &slice, TRUE, TRUE) != GST_H264_PARSER_OK)
        return -EINVAL;
    const GstH264PPS *pps = slice.pps;
    const GstH264SPS *sps = pps->sequence;
    bool idr = nal->type == GST_H264_NAL_SLICE_IDR;
    unsigned slice_type = slice.type % 5;
    if (sps->profile_idc != GST_H264_PROFILE_BASELINE || sps->scaling_matrix_present_flag || pps->pic_scaling_matrix_present_flag ||
        sps->crop_rect_width != TEST_WIDTH || sps->crop_rect_height != TEST_HEIGHT ||
        sps->crop_rect_x || sps->crop_rect_y || sps->pic_width_in_mbs_minus1 != TEST_WIDTH / 16 - 1 ||
        sps->pic_height_in_map_units_minus1 != (TEST_HEIGHT + 15) / 16 - 1 ||
        !sps->frame_mbs_only_flag || sps->chroma_format_idc != 1 ||
        sps->bit_depth_luma_minus8 || sps->bit_depth_chroma_minus8 ||
        sps->pic_order_cnt_type != 2 || sps->num_ref_frames != 1 ||
        pps->num_slice_groups_minus1 || slice.first_mb_in_slice || !nal->ref_idc ||
        slice.dec_ref_pic_marking.long_term_reference_flag ||
        slice.dec_ref_pic_marking.adaptive_ref_pic_marking_mode_flag ||
        (idr ? slice_type != GST_H264_I_SLICE :
               slice_type != GST_H264_P_SLICE || !run->have_reference ||
               slice.num_ref_idx_l0_active_minus1 || slice.ref_pic_list_modification_flag_l0))
        return -ENOTSUP;

    enum { START_BYTES = 3, STREAM_PADDING = 16 };
    if (nal->size > SCRATCH_BYTES - STREAM - START_BYTES - STREAM_PADDING)
        return -EOVERFLOW;
    unsigned frame = run->result->frames;
    unsigned slot = frame % SURFACES;
    unsigned max_frame_num = 1u << (sps->log2_max_frame_num_minus4 + 4);
    if (idr ? slice.frame_num != 0 : slice.frame_num != (run->last_frame_num + 1) % max_frame_num)
        return -ENOTSUP;
    if (idr)
        run->frame_num_offset = 0;
    else if (slice.frame_num < run->last_frame_num)
        run->frame_num_offset += max_frame_num;
    unsigned poc = 2 * (run->frame_num_offset + slice.frame_num);

    uint8_t *scratch = run->scratch.ptr;
    nvdec_h264_pic_s setup;
    nvdec_h264_pic_s *desc = run->kepler.memory.ptr ? &setup : (void *)(scratch + SETUP);
    *desc = (nvdec_h264_pic_s) {
        .stream_len = START_BYTES + nal->size + STREAM_PADDING,
        .slice_count = 1,
        .mbhist_buffer_size = MBHIST_BYTES,
        .frame_mbs_only_flag = sps->frame_mbs_only_flag,
        .PicWidthInMbs = sps->pic_width_in_mbs_minus1 + 1,
        .FrameHeightInMbs = sps->pic_height_in_map_units_minus1 + 1,
        .tileFormat = 1, /* KBL */
        .entropy_coding_mode_flag = pps->entropy_coding_mode_flag,
        .pic_order_present_flag = pps->pic_order_present_flag,
        .num_ref_idx_l0_active_minus1 = pps->num_ref_idx_l0_active_minus1,
        .num_ref_idx_l1_active_minus1 = pps->num_ref_idx_l1_active_minus1,
        .deblocking_filter_control_present_flag = pps->deblocking_filter_control_present_flag,
        .redundant_pic_cnt_present_flag = pps->redundant_pic_cnt_present_flag,
        .transform_8x8_mode_flag = pps->transform_8x8_mode_flag,
        .pitch_luma = TEST_WIDTH,
        .pitch_chroma = TEST_WIDTH,
        .luma_bot_offset = TEST_UV_OFFSET / 2 / 256,
        .chroma_top_offset = TEST_UV_OFFSET / 256,
        .chroma_bot_offset = (TEST_UV_OFFSET + TEST_UV_OFFSET / 4) / 256,
        .chroma_frame_offset = TEST_UV_OFFSET / 256,
        .HistBufferSize = HIST_UNITS,
        .direct_8x8_inference_flag = sps->direct_8x8_inference_flag,
        .weighted_pred_flag = pps->weighted_pred_flag,
        .constrained_intra_pred_flag = pps->constrained_intra_pred_flag,
        .ref_pic_flag = 1,
        .log2_max_frame_num_minus4 = sps->log2_max_frame_num_minus4,
        .chroma_format_idc = sps->chroma_format_idc,
        .pic_order_cnt_type = sps->pic_order_cnt_type,
        .pic_init_qp_minus26 = pps->pic_init_qp_minus26,
        .chroma_qp_index_offset = pps->chroma_qp_index_offset,
        .second_chroma_qp_index_offset = pps->second_chroma_qp_index_offset,
        .weighted_bipred_idc = pps->weighted_bipred_idc,
        .CurrPicIdx = slot,
        .CurrColIdx = slot,
        .frame_num = slice.frame_num,
        .CurrFieldOrderCnt = {poc, poc},
        .output_memory_layout = 0, /* Progressive NV12. */
    };
    if (!idr) {
        unsigned last_poc = poc - 2;
        desc->dpb[0] = (nvdec_dpb_entry_s) {
            .index = run->last_slot, .col_idx = run->last_slot,
            .state = 3, .top_field_marking = 1, .bottom_field_marking = 1,
            .FieldOrderCnt = {last_poc, last_poc}, .FrameIdx = run->last_frame_num,
        };
    }
    memset(desc->WeightScale, 16, sizeof desc->WeightScale);
    if (run->kepler.memory.ptr) {
        memset(desc->WeightScale8x8, 16, sizeof desc->WeightScale8x8);
        int rc = h264_kepler_submit(&run->kepler, run->channel, frame + 1, desc,
                                    nal->data + nal->offset, nal->size, run->surface_va);
        if (rc) {
            run->result->step = run->kepler.step;
            return rc;
        }
    } else {
        *(uint32_t *)(scratch + SLICES) = 0;
        memset(scratch + STATUS, 0, sizeof(nvdec_status_s));
        uint8_t *stream = scratch + STREAM;
        stream[0] = stream[1] = 0;
        stream[2] = 1;
        memcpy(stream + START_BYTES, nal->data + nal->offset, nal->size);
        memset(stream + START_BYTES + nal->size, 0, STREAM_PADDING);

        run->result->step = "submit/wait H.264 picture";
        int rc = submit_picture(run, frame + 1);
        if (rc)
            return rc;
        run->result->step = "check H.264 firmware status";
        const nvdec_status_s *status = (const void *)(scratch + STATUS);
        if (status->mbs_correctly_decoded != (unsigned)(desc->PicWidthInMbs * desc->FrameHeightInMbs) ||
            status->mbs_in_error || status->error_status)
            return -EIO;
    }
    run->last_slot = slot;
    run->last_frame_num = slice.frame_num;
    run->have_reference = true;
    ++run->result->types[idr ? 1 : 2];
    if (run->kepler.memory.ptr) {
        run->result->step = "compare H.264 NV12";
        return kepler_video_compare(&run->kepler, slot, run->expected, run->result);
    }
    return dmabuf_display_compare(run->display, slot, H_SURFACE + slot, run->expected, run->result);
}

static int decode_stream(struct h264_run *run, const uint8_t *bytes, size_t size)
{
    GstH264NalParser *parser = gst_h264_nal_parser_new();
    if (!parser)
        return -ENOMEM;
    int rc = 0;
    for (size_t offset = 0; offset + 3 < size;) {
        run->result->step = "parse H.264 Annex B";
        GstH264NalUnit nal = {0};
        GstH264ParserResult parsed = gst_h264_parser_identify_nalu(parser, bytes, offset, size, &nal);
        if (parsed != GST_H264_PARSER_OK && parsed != GST_H264_PARSER_NO_NAL_END) {
            rc = -EINVAL;
            break;
        }
        size_t next = (size_t)nal.offset + nal.size;
        if (next <= offset || next > size) {
            rc = -EINVAL;
            break;
        }
        offset = next;
        if (nal.type == GST_H264_NAL_SPS || nal.type == GST_H264_NAL_PPS)
            rc = gst_h264_parser_parse_nal(parser, &nal) == GST_H264_PARSER_OK ? 0 : -EINVAL;
        else if (nal.type == GST_H264_NAL_SLICE || nal.type == GST_H264_NAL_SLICE_IDR)
            rc = decode_slice(run, parser, &nal);
        else if ((nal.type >= GST_H264_NAL_SLICE_DPA && nal.type <= GST_H264_NAL_SLICE_DPC) ||
                 (nal.type >= GST_H264_NAL_SLICE_AUX && nal.type <= GST_H264_NAL_SLICE_DEPTH))
            rc = -ENOTSUP;
        if (rc)
            break;
    }
    gst_h264_nal_parser_free(parser);
    return rc;
}

#define CHECK(expr, label) do { result->step = (label); rc = (expr); if (rc) goto done; } while (0)

int h264_test(struct channel *channel, const char *dir, const char *sample, const char *reference,
              struct decode_result *result)
{
    struct h264_run run = {.channel = channel, .result = result};
    uint8_t *data = NULL;
    int rc = 0;
    result->step = "open fixture";
    FILE *input = fixture_open(dir, sample);
    if (!input)
        return -errno;
    run.expected = fixture_open(dir, reference);
    if (!run.expected) {
        rc = -errno;
        goto done;
    }
    result->step = "read H.264 fixture";
    long length = fseek(input, 0, SEEK_END) ? -1 : ftell(input);
    if (length <= 0 || length > 64 * 1024 * 1024) {
        rc = -EIO;
        goto done;
    }
    size_t size = length;
    rewind(input);
    data = malloc(size);
    if (!data || fread(data, 1, size, input) != size) {
        rc = data ? -EIO : -ENOMEM;
        goto done;
    }

    if (channel->profile->reconstruction_class) {
        rc = kepler_video_open(&run.kepler, channel, run.surface_va, SURFACES,
                                 TEST_WIDTH, TEST_HEIGHT, TEST_UV_OFFSET);
        if (rc) {
            result->step = run.kepler.step;
            goto done;
        }
    } else {
        CHECK(channel_sysmem(channel, H_SCRATCH, SCRATCH_BYTES, &run.scratch), "allocate H.264 scratch");
        memset(run.scratch.ptr, 0, SCRATCH_BYTES);
        CHECK(channel_map(channel, H_SCRATCH, SCRATCH_BYTES, DMA_4KB | DMA_COHERENT, &run.scratch_va),
              "map H.264 scratch");
        for (unsigned i = 0; i < SURFACES; ++i) {
            CHECK(dmabuf_alloc_vram(channel->rm, H_SURFACE + i, SURFACE_BYTES), "allocate H.264 VRAM");
            CHECK(channel_map(channel, H_SURFACE + i, SURFACE_BYTES, DMA_DEFER_TLB | DMA_4KB, &run.surface_va[i]),
                  "map H.264 VRAM");
        }
        CHECK(channel_invalidate(channel), "invalidate H.264 GPU TLB");
        CHECK(dmabuf_display_open(&run.display, channel, TEST_WIDTH, TEST_HEIGHT,
                                  TEST_UV_OFFSET, 8, SURFACES, SURFACE_BYTES,
                                  &result->display_native_modifier, true, false), "open H.264 EGL renderer");
    }
    rc = decode_stream(&run, data, size);
    if (rc)
        goto done;
    CHECK(!result->types[1] || !result->types[2] ? -EINVAL : 0, "check H.264 I/P coverage");
    CHECK(fgetc(run.expected) != EOF || ferror(run.expected) ? -EIO : 0, "check H.264 reference frame count");
done:
    kepler_video_close(&run.kepler);
    dmabuf_display_close(run.display);
    if (run.scratch.base)
        munmap(run.scratch.base, run.scratch.maplen);
    if (run.expected)
        fclose(run.expected);
    fclose(input);
    free(data);
    return rc;
}
