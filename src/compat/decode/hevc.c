#include "codec.h"
#include "dmabuf.h"
#include "dmabuf_display.h"
#include <classes/video/nvdec_drv.h>

#define GST_USE_UNSTABLE_API
#include <gst/codecparsers/gsth265parser.h>

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

enum {
    H_SCRATCH = 0x70, H_SURFACE, SURFACES = 4, SURFACE_BYTES = 0x60000,
    SETUP = 0, SCALING = 0x200, TILES = 0x600, STATUS = 0x800,
    STREAM = 0x1000, FILTER = 0x110000, INTRA_TOP = 0x380000,
    AUX_4DC = 0x390000, COLOC = 0x3a0000, SCRATCH_BYTES = 0x3b0000,
    ADDRESS_UNIT = 256,
    /* Shared offsets and per-picture co-located buffer stride for the fixture geometry. */
    SAO_UNITS = 0x36a, BSD_UNITS = 0x1eba, COLOC_UNITS = 0x40,
    /* The larger CFB0 scratch regions also fit C2B0 at 640x360. */
    FILTER_ABOVE_UNITS = 0x1f95, SAO_ABOVE_UNITS = 0x251c,
};

struct hevc_run {
    struct channel *channel;
    struct decode_result *result;
    struct dmabuf_display *display;
    FILE *expected;
    rm_mapping scratch;
    uint64_t scratch_va, surface_va[SURFACES];
    int surface_poc[SURFACES];
    unsigned reference_mask;
    int previous_poc;
};

_Static_assert(sizeof(nvdec_hevc_pic_s) <= SCALING, "HEVC setup overlaps scaling storage");
_Static_assert(COLOC + SURFACES * COLOC_UNITS * ADDRESS_UNIT <= SCRATCH_BYTES,
               "HEVC co-located buffers exceed scratch allocation");

static int submit_picture(struct hevc_run *run, unsigned fence)
{
    uint64_t scratch = run->scratch_va;
    enum {
        CONTROL = DRF_DEF(C9B0, _SET_CONTROL_PARAMS, _CODEC_TYPE, _HEVC) |
                  DRF_NUM(C9B0, _SET_CONTROL_PARAMS, _GPTIMER_ON, 1) |
                  DRF_NUM(C9B0, _SET_CONTROL_PARAMS, _ERR_CONCEAL_ON, 1) |
                  DRF_NUM(C9B0, _SET_CONTROL_PARAMS, _MBTIMER_ON, 1),
        /* CFB0 VDPAU binds this writable buffer. The public class header does not name it. */
        SET_AUX_OFFSET = 0x4dc,
    };
    if ((scratch + SCRATCH_BYTES - 1) >> 40)
        return -EOVERFLOW;
    for (unsigned i = 0; i < SURFACES; ++i)
        if ((run->surface_va[i] + SURFACE_BYTES - 1) >> 40)
            return -EOVERFLOW;

#define WORD(method, value) PB_INC(SUBCH_NVDEC, NVC9B0_##method, 1), (value)
#define ADDR(method, offset) WORD(method, (scratch + (offset)) / ADDRESS_UNIT)
    const uint32_t setup[] = {
        WORD(SET_APPLICATION_ID, NVC9B0_SET_APPLICATION_ID_ID_HEVC),
        WORD(SET_CONTROL_PARAMS, CONTROL),
        ADDR(SET_DRV_PIC_SETUP_OFFSET, SETUP),
        ADDR(SET_IN_BUF_BASE_OFFSET, STREAM),
        ADDR(HEVC_SET_SCALING_LIST_OFFSET, SCALING),
        ADDR(HEVC_SET_TILE_SIZES_OFFSET, TILES),
        ADDR(HEVC_SET_FILTER_BUFFER_OFFSET, FILTER),
    };
    const uint32_t top[] = { ADDR(SET_INTRA_TOP_BUF_OFFSET, INTRA_TOP) };
    const uint32_t extra[] = {
        PB_INC(SUBCH_NVDEC, SET_AUX_OFFSET, 1), (scratch + AUX_4DC) / ADDRESS_UNIT,
    };
    const uint32_t execute[] = {
        ADDR(SET_COLOC_DATA_OFFSET, COLOC),
        ADDR(SET_NVDEC_STATUS_OFFSET, STATUS),
        PB_INC(SUBCH_NVDEC, NVC9B0_SET_PICTURE_LUMA_OFFSET0, SURFACES),
        run->surface_va[0] / ADDRESS_UNIT, run->surface_va[1] / ADDRESS_UNIT,
        run->surface_va[2] / ADDRESS_UNIT, run->surface_va[3] / ADDRESS_UNIT,
        PB_INC(SUBCH_NVDEC, NVC9B0_SET_PICTURE_CHROMA_OFFSET0, SURFACES),
        (run->surface_va[0] + TEST_UV_OFFSET) / ADDRESS_UNIT,
        (run->surface_va[1] + TEST_UV_OFFSET) / ADDRESS_UNIT,
        (run->surface_va[2] + TEST_UV_OFFSET) / ADDRESS_UNIT,
        (run->surface_va[3] + TEST_UV_OFFSET) / ADDRESS_UNIT,
        WORD(EXECUTE, DRF_DEF(C9B0, _EXECUTE, _NOTIFY, _DISABLE) |
                      DRF_NUM(C9B0, _EXECUTE, _AWAKEN, 1)),
    };
#undef ADDR
#undef WORD
    enum { MAX_BYTES = sizeof setup + sizeof top + sizeof extra + sizeof execute };
    _Static_assert(MAX_BYTES <= (unsigned)PB_PICTURE_BYTES, "HEVC command slot");
    uint32_t words[MAX_BYTES / sizeof(uint32_t)];
    size_t count = sizeof setup / sizeof *words;
    memcpy(words, setup, sizeof setup);
    if (run->channel->video.intra_top) {
        memcpy(words + count, top, sizeof top);
        count += sizeof top / sizeof *top;
    }
    if (run->channel->video.scratch_4dc) {
        memcpy(words + count, extra, sizeof extra);
        count += sizeof extra / sizeof *words;
    }
    memcpy(words + count, execute, sizeof execute);
    return channel_submit_picture(run->channel, words, count + sizeof execute / sizeof *words, fence);
}

static int bind_references(struct hevc_run *run, nvdec_hevc_pic_s *desc, const GstH265SliceHdr *slice,
                           int poc, unsigned *retained)
{
    const GstH265SPS *sps = slice->pps->sps;
    const GstH265ShortTermRefPicSet *rps = slice->short_term_ref_pic_set_sps_flag ?
        &sps->short_term_ref_pic_set[slice->short_term_ref_pic_set_idx] : &slice->short_term_ref_pic_sets;
    if (rps->NumPositivePics || rps->NumNegativePics >= SURFACES)
        return -ENOTSUP;
    unsigned active = 0, refs = 0;
    for (unsigned i = 0; i < rps->NumNegativePics; ++i) {
        int delta = rps->DeltaPocS0[i];
        if (delta >= 0 || delta < -127)
            return -ENOTSUP;
        unsigned index = 0;
        while (index < SURFACES && (!(run->reference_mask & (1u << index)) ||
                                   run->surface_poc[index] != poc + delta))
            ++index;
        if (index == SURFACES)
            return -EINVAL;
        *retained |= 1u << index;
        desc->RefDiffPicOrderCnts[index] = -delta;
        ++refs;
        if (rps->UsedByCurrPicS0[i])
            desc->initreflistidxl0[active++] = index;
    }
    if (!active)
        return -ENOTSUP;
    desc->num_ref_frames = refs;
    /* The firmware trace fills the unused list positions with the first reference. */
    for (unsigned i = active; i < 16; ++i)
        desc->initreflistidxl0[i] = desc->initreflistidxl0[0];
    for (unsigned i = 0; i < 16; ++i)
        if (!desc->RefDiffPicOrderCnts[i])
            desc->RefDiffPicOrderCnts[i] = poc;
    return 0;
}

static void setup_picture(nvdec_hevc_pic_s *desc, const struct nvdec_config *video,
                          const GstH265SliceHdr *slice, bool idr, unsigned bytes)
{
    const GstH265PPS *pps = slice->pps;
    const GstH265SPS *sps = pps->sps;
    unsigned log2_ctb_min = sps->log2_min_luma_coding_block_size_minus3 + 3;
    unsigned log2_tb_min = sps->log2_min_transform_block_size_minus2 + 2;
    *desc = (nvdec_hevc_pic_s) {
        .stream_len = bytes,
        .tileformat = 1, /* KBL */
        .sw_start_code_e = 1,
        .framestride = {TEST_WIDTH, TEST_WIDTH},
        .colMvBuffersize = COLOC_UNITS,
        .HevcSaoBufferOffset = SAO_UNITS,
        .HevcBsdCtrlOffset = BSD_UNITS,
        .pic_width_in_luma_samples = sps->pic_width_in_luma_samples,
        .pic_height_in_luma_samples = sps->pic_height_in_luma_samples,
        .chroma_format_idc = sps->chroma_format_idc,
        .bit_depth_luma = 8,
        .bit_depth_chroma = 8,
        .log2_min_luma_coding_block_size = log2_ctb_min,
        .log2_max_luma_coding_block_size = log2_ctb_min + sps->log2_diff_max_min_luma_coding_block_size,
        .log2_min_transform_block_size = log2_tb_min,
        .log2_max_transform_block_size = log2_tb_min + sps->log2_diff_max_min_transform_block_size,
        .max_transform_hierarchy_depth_inter = sps->max_transform_hierarchy_depth_inter,
        .max_transform_hierarchy_depth_intra = sps->max_transform_hierarchy_depth_intra,
        .amp_enable_flag = sps->amp_enabled_flag,
        .sample_adaptive_offset_enabled_flag = sps->sample_adaptive_offset_enabled_flag,
        .sps_temporal_mvp_enabled_flag = sps->temporal_mvp_enabled_flag,
        .strong_intra_smoothing_enabled_flag = sps->strong_intra_smoothing_enabled_flag,
        .dependent_slice_segments_enabled_flag = pps->dependent_slice_segments_enabled_flag,
        .output_flag_present_flag = pps->output_flag_present_flag,
        .num_extra_slice_header_bits = pps->num_extra_slice_header_bits,
        .sign_data_hiding_enabled_flag = pps->sign_data_hiding_enabled_flag,
        .cabac_init_present_flag = pps->cabac_init_present_flag,
        .num_ref_idx_l0_default_active = pps->num_ref_idx_l0_default_active_minus1 + 1,
        .num_ref_idx_l1_default_active = pps->num_ref_idx_l1_default_active_minus1 + 1,
        .init_qp = pps->init_qp_minus26 + 26,
        .constrained_intra_pred_flag = pps->constrained_intra_pred_flag,
        .transform_skip_enabled_flag = pps->transform_skip_enabled_flag,
        .cu_qp_delta_enabled_flag = pps->cu_qp_delta_enabled_flag,
        .diff_cu_qp_delta_depth = pps->diff_cu_qp_delta_depth,
        .pps_cb_qp_offset = pps->cb_qp_offset,
        .pps_cr_qp_offset = pps->cr_qp_offset,
        .pps_beta_offset = pps->beta_offset_div2 * 2,
        .pps_tc_offset = pps->tc_offset_div2 * 2,
        .pps_slice_chroma_qp_offsets_present_flag = pps->slice_chroma_qp_offsets_present_flag,
        .loop_filter_across_slices_enabled_flag = pps->loop_filter_across_slices_enabled_flag,
        .deblocking_filter_control_present_flag = pps->deblocking_filter_control_present_flag,
        .deblocking_filter_override_enabled_flag = pps->deblocking_filter_override_enabled_flag,
        .pps_deblocking_filter_disabled_flag = pps->deblocking_filter_disabled_flag,
        .lists_modification_present_flag = pps->lists_modification_present_flag,
        .log2_parallel_merge_level = pps->log2_parallel_merge_level_minus2 + 2,
        .slice_segment_header_extension_present_flag = pps->slice_segment_header_extension_present_flag,
        .IDR_picture_flag = idr,
        .RAP_picture_flag = idr,
        .pattern_id = 2, /* Dither table selector observed in the 8-bit traces. */
        .log2_max_pic_order_cnt_lsb_minus4 = sps->log2_max_pic_order_cnt_lsb_minus4,
        .num_short_term_ref_pic_sets = sps->num_short_term_ref_pic_sets,
        /* The byte is reserved in the public header. Follow the class-specific capture. */
        .reserved6 = video->native_nv12,
        .v1.hevc_main10_444_ext.log2MaxTransformSkipSize = 2,
        .v1.hevc_main10_444_ext.HevcFltAboveOffset = FILTER_ABOVE_UNITS,
        .v1.hevc_main10_444_ext.HevcSaoAboveOffset = SAO_ABOVE_UNITS,
    };
    if (!idr) {
        desc->sw_hdr_skip_length = sps->log2_max_pic_order_cnt_lsb_minus4 + 5;
        if (slice->short_term_ref_pic_set_sps_flag) {
            unsigned sets = sps->num_short_term_ref_pic_sets;
            while (sets > 1) {
                ++desc->sw_hdr_skip_length;
                sets = (sets + 1) / 2;
            }
        } else {
            desc->sw_hdr_skip_length += slice->short_term_ref_pic_set_size;
            desc->num_delta_pocs_of_rps_idx = slice->short_term_ref_pic_sets.NumDeltaPocsOfRefRpsIdx;
        }
    }
}

static int decode_picture(struct hevc_run *run, const GstH265NalUnit *nal, const GstH265SliceHdr *slice)
{
    const GstH265PPS *pps = slice->pps;
    const GstH265SPS *sps = pps->sps;
    bool idr = GST_H265_IS_NAL_TYPE_IDR(nal->type);
    if (sps->profile_tier_level.profile_idc != GST_H265_PROFILE_IDC_MAIN || sps->max_sub_layers_minus1 ||
        sps->chroma_format_idc != 1 || sps->bit_depth_luma_minus8 || sps->bit_depth_chroma_minus8 ||
        sps->pic_width_in_luma_samples != TEST_WIDTH || sps->pic_height_in_luma_samples != TEST_HEIGHT ||
        sps->conformance_window_flag || sps->max_num_reorder_pics[0] ||
        sps->scaling_list_enabled_flag || sps->pcm_enabled_flag || sps->long_term_ref_pics_present_flag ||
        sps->sps_extension_flag || pps->pps_extension_flag || pps->tiles_enabled_flag ||
        pps->entropy_coding_sync_enabled_flag || pps->dependent_slice_segments_enabled_flag ||
        pps->weighted_pred_flag || pps->weighted_bipred_flag || pps->transquant_bypass_enabled_flag ||
        !slice->first_slice_segment_in_pic_flag || !slice->pic_output_flag || nal->layer_id ||
        pps->PicWidthInCtbsY != 10 || pps->PicHeightInCtbsY != 6 ||
        (idr ? slice->type != GST_H265_I_SLICE :
               nal->type != GST_H265_NAL_SLICE_TRAIL_R || slice->type != GST_H265_P_SLICE ||
               slice->num_ref_idx_l0_active_minus1 || !run->reference_mask ||
               slice->ref_pic_list_modification.ref_pic_list_modification_flag_l0))
        return -ENOTSUP;

    enum { START_BYTES = 3 };
    if (nal->size > FILTER - STREAM - START_BYTES)
        return -EOVERFLOW;
    unsigned max_poc = 1u << (sps->log2_max_pic_order_cnt_lsb_minus4 + 4);
    int poc = idr ? 0 : run->previous_poc + 1;
    if (!idr && slice->pic_order_cnt_lsb != (unsigned)poc % max_poc)
        return -ENOTSUP;
    uint8_t *scratch = run->scratch.ptr;
    nvdec_hevc_pic_s *desc = (void *)(scratch + SETUP);
    setup_picture(desc, &run->channel->video, slice, idr, START_BYTES + nal->size);
    unsigned retained = 0;
    if (!idr) {
        run->result->step = "resolve HEVC reference picture set";
        int rc = bind_references(run, desc, slice, poc, &retained);
        if (rc)
            return rc;
    }
    unsigned slot = 0;
    while (retained & (1u << slot))
        ++slot;
    desc->curr_pic_idx = slot;
    uint16_t *tiles = (void *)(scratch + TILES);
    tiles[0] = pps->PicWidthInCtbsY;
    tiles[1] = pps->PicHeightInCtbsY;
    uint8_t *stream = scratch + STREAM;
    stream[0] = stream[1] = 0;
    stream[2] = 1;
    memcpy(stream + START_BYTES, nal->data + nal->offset, nal->size);
    memset(scratch + STATUS, 0, sizeof(nvdec_status_s));

    run->result->step = "submit/wait HEVC picture";
    int rc = submit_picture(run, run->result->frames + 1);
    if (rc)
        return rc;
    run->result->step = "check HEVC firmware status";
    const nvdec_status_s *status = (const void *)(scratch + STATUS);
    if (status->mbs_correctly_decoded != TEST_WIDTH / 16 * ((TEST_HEIGHT + 15) / 16) ||
        status->mbs_in_error || status->error_status || status->slice_header_error_code)
        return -EIO;

    run->surface_poc[slot] = poc;
    run->reference_mask = retained | (1u << slot);
    run->previous_poc = poc;
    ++run->result->types[idr ? 1 : 2];
    return dmabuf_display_compare(run->display, slot, H_SURFACE + slot, run->expected, run->result);
}

static int decode_stream(struct hevc_run *run, const uint8_t *bytes, size_t size)
{
    GstH265Parser *parser = gst_h265_parser_new();
    if (!parser)
        return -ENOMEM;
    int rc = 0;
    for (size_t offset = 0; offset + 4 < size;) {
        run->result->step = "parse HEVC Annex B";
        GstH265NalUnit nal = {0};
        GstH265ParserResult parsed = gst_h265_parser_identify_nalu(parser, bytes, offset, size, &nal);
        if (parsed != GST_H265_PARSER_OK && parsed != GST_H265_PARSER_NO_NAL_END) {
            rc = -EINVAL;
            break;
        }
        size_t next = (size_t)nal.offset + nal.size;
        if (next <= offset || next > size) {
            rc = -EINVAL;
            break;
        }
        offset = next;
        if (nal.type == GST_H265_NAL_SPS) {
            GstH265SPS sps = {0};
            rc = gst_h265_parser_parse_sps(parser, &nal, &sps, TRUE) == GST_H265_PARSER_OK ? 0 : -EINVAL;
        } else if (nal.type == GST_H265_NAL_VPS || nal.type == GST_H265_NAL_PPS) {
            rc = gst_h265_parser_parse_nal(parser, &nal) == GST_H265_PARSER_OK ? 0 : -EINVAL;
        } else if (nal.type < GST_H265_NAL_VPS) {
            GstH265SliceHdr slice = {0};
            if (gst_h265_parser_parse_slice_hdr(parser, &nal, &slice) == GST_H265_PARSER_OK)
                rc = decode_picture(run, &nal, &slice);
            else
                rc = -EINVAL;
            gst_h265_slice_hdr_free(&slice);
        }
        if (rc)
            break;
    }
    gst_h265_parser_free(parser);
    return rc;
}

#define CHECK(expr, label) do { result->step = (label); rc = (expr); if (rc) goto done; } while (0)

int hevc_test(struct channel *channel, const char *dir, const char *sample, const char *reference,
              struct decode_result *result)
{
    struct hevc_run run = {.channel = channel, .result = result};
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
    result->step = "read HEVC fixture";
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

    CHECK(channel_sysmem(channel, H_SCRATCH, SCRATCH_BYTES, &run.scratch), "allocate HEVC scratch");
    memset(run.scratch.ptr, 0, SCRATCH_BYTES);
    CHECK(channel_map(channel, H_SCRATCH, SCRATCH_BYTES, DMA_4KB | DMA_COHERENT, &run.scratch_va),
          "map HEVC scratch");
    for (unsigned i = 0; i < SURFACES; ++i) {
        CHECK(dmabuf_alloc_vram(channel->rm, H_SURFACE + i, SURFACE_BYTES), "allocate HEVC VRAM");
        CHECK(channel_map(channel, H_SURFACE + i, SURFACE_BYTES, DMA_DEFER_TLB | DMA_4KB, &run.surface_va[i]),
              "map HEVC VRAM");
    }
    CHECK(channel_invalidate(channel), "invalidate HEVC GPU TLB");
    CHECK(dmabuf_display_open(&run.display, channel, TEST_WIDTH, TEST_HEIGHT,
                                  TEST_UV_OFFSET, 8, SURFACES, SURFACE_BYTES,
                              &result->display_native_modifier, true, false), "open HEVC EGL renderer");
    rc = decode_stream(&run, data, size);
    if (rc)
        goto done;
    CHECK(!result->types[1] || !result->types[2] ? -EINVAL : 0, "check HEVC I/P coverage");
    CHECK(fgetc(run.expected) != EOF || ferror(run.expected) ? -EIO : 0, "check HEVC reference frame count");
done:
    dmabuf_display_close(run.display);
    if (run.scratch.base)
        munmap(run.scratch.base, run.scratch.maplen);
    if (run.expected)
        fclose(run.expected);
    fclose(input);
    free(data);
    return rc;
}
