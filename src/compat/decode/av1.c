#include "codec.h"
#include "dmabuf.h"
#include "dmabuf_display.h"
#include "av1_stream.h"
#include "av1_grain.h"
#include <classes/video/nvdec_drv.h>
#include <errno.h>
#include <string.h>
#include <sys/mman.h>

/* Single-tile AV1 decode. See docs/av1-nvdec.md for the firmware ABI. */
enum {
    H_SCRATCH = 0x70, H_DEST,
    SCRATCH_BYTES = 0x200000, CDF_WRITE = 0x2b000, CDF_READ = 0x2e000, CDF_BYTES = 0x3000,
    SETUP = 0x49000, TILE = SETUP + 0x300, GLOBAL_MODEL = SETUP + 0x1300,
    FILM_GRAIN = SETUP + 0x1400, STATUS = SETUP + 0x4700,
    COLOC = 0xe0000, SEGMENT_WRITE = 0xe4000, FILTER = 0x120000,
    FILTER_UNKNOWN = FILTER + 0x41a00, INTRA_TOP = FILTER + 0x43800, STREAM = 0x180000,
    AV1_APPLICATION = 0x12,
    MAX_RECONSTRUCTIONS = 32,
    AUX_CDF = 0, AUX_MV = CDF_BYTES,
    AUX_SEGMENT = AUX_MV + AV1_TEMPORAL_MV_BUF_SIZE(TEST_WIDTH, TEST_HEIGHT),
    AUX_STRIDE = AUX_SEGMENT + AV1_SEGMENT_ID_BUF_SIZE(TEST_WIDTH, TEST_HEIGHT),
    AV1_AUX_BASE = SCRATCH_BYTES, AV1_AUX_END = AV1_AUX_BASE + MAX_RECONSTRUCTIONS * AUX_STRIDE,
};

_Static_assert(sizeof(nvdec_av1_pic_s) == 572, "AV1 descriptor ABI");
_Static_assert(FILM_GRAIN + sizeof(AV1FilmGrainMemory) <= STATUS, "AV1 film grain scratch");

static int read_fixture(const char *dir, const char *name, void *data, size_t bytes)
{
    FILE *f = fixture_open(dir, name);
    if (!f)
        return -errno;
    int rc = fread(data, 1, bytes, f) == bytes && fgetc(f) == EOF && !ferror(f) ? 0 : -EINVAL;
    fclose(f);
    return rc;
}

struct av1_reconstruction {
    bool grain, grain_overlap;
    uint64_t va;
    unsigned order_hint, segment_source, coded_mi_cols;
    unsigned ref_hints[7];
    bool intra, temporal_segment_update, chained_segment_update, loop_restoration, superres;
};

struct av1_bindings {
    uint64_t dest, display, refs[7], mv_read[3], mv_write, segment_read, segment_write, cdf_read, cdf_write;
};

struct av1_picture_input {
    uint8_t *scratch;
    unsigned depth, cdf_category;
    bool prepared, inter, extended_setup;
    struct av1_reconstruction *frames;
    struct av1_bindings *bindings;
    uint64_t scratch_va;
};

static uint64_t av1_aux(uint64_t base, unsigned id, unsigned offset)
{
    return base + AV1_AUX_BASE + (id - 1) * AUX_STRIDE + offset;
}

static int order_distance(unsigned a, unsigned b, unsigned bits)
{
    if (!bits)
        return 0;
    unsigned modulus = 1u << bits;
    unsigned delta = (a - b) & (modulus - 1);
    return delta >= modulus / 2 ? (int)delta - (int)modulus : (int)delta;
}

static void bind_av1_references(const struct av1_stream_picture *picture, struct av1_picture_input *input,
                               nvdec_av1_pic_s *desc)
{
    const GstAV1FrameHeaderOBU *header = picture->header;
    struct av1_reconstruction *frame = &input->frames[picture->reconstruction - 1];
    struct av1_bindings *bind = input->bindings;
    unsigned bits = picture->sequence->order_hint_bits;
    unsigned coded_width = header->frame_width;
    unsigned output_width = header->upscaled_width;
    enum { REF_SCALE_ONE = 1 << 14 };
    unsigned x_scale = (output_width * REF_SCALE_ONE + coded_width / 2) / coded_width;
    frame->order_hint = header->order_hint;
    frame->coded_mi_cols = 2 * ((coded_width + 7) / 8);
    frame->intra = header->frame_is_intra;
    bind->dest = frame->va;
    for (unsigned i = 0; i < 7; ++i) {
        unsigned ref = picture->references[i];
        bind->refs[i] = ref ? input->frames[ref - 1].va : frame->va;
        if (!ref)
            continue;
        frame->ref_hints[i] = input->frames[ref - 1].order_hint;
        /* At a 7-bit order-hint wrap, relative distance can be -64 in both
         * directions; compute each direction rather than negating one. */
        int distance = order_distance(frame->order_hint, frame->ref_hints[i], bits);
        int ref_to_cur = order_distance(frame->ref_hints[i], frame->order_hint, bits);
        /* Reference surfaces are stored at the upscaled output width. */
        desc->ref_frame[i].info = desc->current_frame;
        desc->ref_frame[i].info.width = output_width;
        desc->ref_frame[i].sf = (scale_factors_reference_s){ x_scale, REF_SCALE_ONE };
        desc->ref_scaling_enable |= x_scale != REF_SCALE_ONE;
        desc->ref_frame[i].frame_off = distance;
        desc->ref_frame[i].roffset = ref_to_cur;
        desc->ref_frame[i].sign_bias = ref_to_cur > 0;
    }
    if (!header->use_ref_frame_mvs)
        return;

    /* Firmware motion-field inputs follow AV1 projection order. */
    enum { LAST, LAST2, GOLDEN = 3, BWDREF, ALTREF2, ALTREF, MAX_FRAME_DISTANCE = 31 };
    static const unsigned candidates[] = {LAST, BWDREF, ALTREF2, ALTREF, LAST2};
    unsigned type[3] = {0}, count = 0, backward = 0;
    for (unsigned i = 0; i < sizeof candidates / sizeof *candidates && count < 3; ++i) {
        unsigned r = candidates[i], id = picture->references[r];
        if (!id)
            continue;
        const struct av1_reconstruction *ref = &input->frames[id - 1];
        int distance = order_distance(frame->order_hint, ref->order_hint, bits);
        if (distance > MAX_FRAME_DISTANCE || distance < -MAX_FRAME_DISTANCE ||
            (r == LAST && ref->ref_hints[ALTREF] == frame->ref_hints[GOLDEN]) ||
            (r >= BWDREF && (distance >= 0 || backward == 2)) || (r == LAST2 && backward == 2) ||
            ref->intra || ref->coded_mi_cols != frame->coded_mi_cols)
            continue;
        bind->mv_read[count] = av1_aux(input->scratch_va, id, AUX_MV);
        type[count] = r + 1;
        for (unsigned j = 0; j < 7; ++j) {
            int ref_distance = order_distance(ref->order_hint, ref->ref_hints[j], bits);
            desc->mfmv_offset[count][j] = ref_distance;
            desc->mfmv_side[count][j] = ref_distance < 0;
        }
        backward += r >= BWDREF;
        ++count;
    }
    desc->use_temporal0_mvs = count > 0;
    desc->use_temporal1_mvs = count > 1;
    desc->use_temporal2_mvs = count > 2;
    desc->mf1_type = type[0];
    desc->mf2_type = type[1];
    desc->mf3_type = type[2];
}

/* AV1 upscaling filter phase and step, separately for luma and chroma. */
static void superres_filter(unsigned coded, unsigned output, unsigned short *step,
                            unsigned short *initial_subpel)
{
    enum { SCALE_ONE = 1 << 14, EXTRA_HALF = 1 << 7 };
    int in_width = coded, out_width = output;
    int scaled_width = in_width * SCALE_ONE;
    int step_x = (scaled_width + out_width / 2) / out_width;
    int error = out_width * step_x - scaled_width;
    int phase = ((in_width - out_width) * (SCALE_ONE / 2) + out_width / 2) /
                out_width + EXTRA_HALF - error / 2;
    *step = step_x;
    *initial_subpel = phase & (SCALE_ONE - 1);
}

static int prepare_picture(const struct av1_stream_picture *picture, void *opaque)
{
    struct av1_picture_input *input = opaque;
    const GstAV1FrameHeaderOBU *h = picture->header;
    const GstAV1SequenceHeaderOBU *seq = picture->sequence;
    if ((!input->inter && (input->prepared || h->frame_type != GST_AV1_KEY_FRAME || !h->show_frame)) ||
        h->show_existing_frame || h->upscaled_width != TEST_WIDTH || h->frame_height != TEST_HEIGHT ||
        h->frame_width < TEST_WIDTH / 2 || h->frame_width > TEST_WIDTH ||
        seq->bit_depth != input->depth || seq->num_planes != 3 ||
        (!picture->input_cdf.reconstruction && picture->input_cdf.default_category < 2) ||
        !seq->color_config.subsampling_x || !seq->color_config.subsampling_y ||
        picture->tile_bytes > SCRATCH_BYTES - STREAM)
        return -ENOTSUP;

    const GstAV1QuantizationParams *q = &h->quantization_params;
    const GstAV1LoopFilterParams *lf = &h->loop_filter_params;
    const GstAV1CDEFParams *cdef = &h->cdef_params;
    if (!input->inter && seq->film_grain_params_present)
        return -ENOTSUP;

    enum { KBL = 1, IDENTITY_SCALE = 1 << 14, WARP_IDENTITY_COEFF = 1 << 16 };
    unsigned stride = TEST_WIDTH * (input->depth == 10 ? 2 : 1) / 16;
    unsigned sb = seq->use_128x128_superblock ? 128 : 64;
    enum {
        FILTER_VERT = AV1_DBLK_TOP_BUF_SIZE(TEST_WIDTH),
        CDEF_VERT = FILTER_VERT + AV1_DBLK_LEFT_BUF_SIZE(TEST_HEIGHT),
        HUS_VERT = CDEF_VERT + AV1_CDEF_LEFT_BUF_SIZE(TEST_HEIGHT),
        LR_VERT = HUS_VERT + AV1_HUS_LEFT_BUF_SIZE(TEST_HEIGHT),
        FGS_VERT = LR_VERT + AV1_LR_LEFT_BUF_SIZE(TEST_HEIGHT),
    };
    nvdec_av1_pic_s desc = {
        .gptimer_timeout_value = 0x04d3f640,
        .reserved12 = input->extended_setup && input->depth == 8 && !input->inter ? UINT16_MAX : 0,
        .stream_len = picture->tile_bytes < 16 ? 16 : picture->tile_bytes,
        .use_128x128_superblock = seq->use_128x128_superblock,
        .chroma_format = 1,
        .bit_depth = seq->bit_depth,
        .enable_fgs = h->film_grain_params.apply_grain,
        .enable_filter_intra = seq->enable_filter_intra,
        .enable_intra_edge_filter = seq->enable_intra_edge_filter,
        .enable_interintra_compound = seq->enable_interintra_compound,
        .enable_masked_compound = seq->enable_masked_compound,
        .enable_dual_filter = seq->enable_dual_filter,
        .enable_jnt_comp = seq->enable_jnt_comp,
        .enable_cdef = seq->enable_cdef && !h->allow_intrabc && !h->coded_lossless,
        .frame_type = h->frame_type,
        .show_frame = h->show_frame,
        .disable_cdf_update = h->disable_cdf_update,
        .allow_screen_content_tools = h->allow_screen_content_tools,
        .cur_frame_force_integer_mv = h->force_integer_mv || h->frame_is_intra,
        .allow_intrabc = h->allow_intrabc,
        .interp_filter = h->interpolation_filter,
        .allow_high_precision_mv = h->allow_high_precision_mv,
        .switchable_motion_mode = h->is_motion_mode_switchable,
        .use_ref_frame_mvs = h->use_ref_frame_mvs,
        .frame_reference_mode = h->reference_select ? 2 : 0,
        .skip_mode_flag = h->skip_mode_present,
        .skip_ref0 = h->skip_mode_frame[0],
        .skip_ref1 = h->skip_mode_frame[1],
        .allow_warp = h->allow_warped_motion,
        .refresh_frame_context = !h->disable_frame_end_update_cdf,
        .delta_q_present_flag = q->delta_q_present,
        .delta_q_res = q->delta_q_res,
        .delta_lf_present_flag = lf->delta_lf_present,
        .delta_lf_res = lf->delta_lf_res,
        .delta_lf_multi = lf->delta_lf_multi,
        .coded_lossless = h->coded_lossless,
        .tile_cols = 1,
        .tile_rows = 1,
        .context_update_tile_id = h->tile_info.context_update_tile_id,
        .frame_tx_mode = h->tx_mode == GST_AV1_TX_MODE_SELECT ? 4 :
                         h->tx_mode == GST_AV1_TX_MODE_LARGEST ? 3 : 0,
        .reduced_tx_set_used = h->reduced_tx_set,
        .scale_denom_minus9 = h->use_superres ? h->superres_denom - GST_AV1_SUPERRES_DENOM_MIN : 0,
        .superres_is_scaled = h->use_superres,
        .superres_upscaled_width = h->upscaled_width,
        /* Value observed with super-resolution disabled on this firmware. */
        .superres_luma_step = 14,
        .superres_chroma_step = 14,
        .base_qindex = q->base_q_idx,
        .y_dc_delta_q = q->delta_q_y_dc,
        .u_dc_delta_q = q->delta_q_u_dc,
        .v_dc_delta_q = q->delta_q_v_dc,
        .u_ac_delta_q = q->delta_q_u_ac,
        .v_ac_delta_q = q->delta_q_v_ac,
        .qm_y = q->using_qmatrix ? q->qm_y : 15,
        .qm_u = q->using_qmatrix ? q->qm_u : 15,
        .qm_v = q->using_qmatrix ? q->qm_v : 15,
        .filter_level = { lf->loop_filter_level[0], lf->loop_filter_level[1] },
        .filter_level_u = lf->loop_filter_level[2],
        .filter_level_v = lf->loop_filter_level[3],
        .lf_sharpness_level = lf->loop_filter_sharpness,
        .lr_unit_size = 0x3f, /* Three unused restoration units in this mode. */
        .current_frame = { h->frame_width, TEST_HEIGHT, { stride, stride }, 0 },
        .tileformat = KBL,
        .Av1FltVertOffset = FILTER_VERT / 256,
        .Av1CdefVertOffset = CDEF_VERT / 256,
        .Av1LrVertOffset = LR_VERT / 256,
        .Av1HusVertOffset = HUS_VERT / 256,
        .Av1FgsVertOffset = FGS_VERT / 256,
    };
    if (h->use_superres) {
        superres_filter(h->frame_width, h->upscaled_width,
                        &desc.superres_luma_step, &desc.superres_init_luma_subpel_x);
        superres_filter((h->frame_width + 1) / 2, (h->upscaled_width + 1) / 2,
                        &desc.superres_chroma_step, &desc.superres_init_chroma_subpel_x);
    }
    if (desc.enable_fgs)
        av1_prepare_grain(&h->film_grain_params, seq->bit_depth, &desc.fgs_cfg,
                          (AV1FilmGrainMemory *)(input->scratch + FILM_GRAIN));
    const GstAV1LoopRestorationParams *lr = &h->loop_restoration_params;
    /* The parser supplies the decoded type enum and each plane's unit size
     * in samples. The descriptor packs each value into two bits per plane. */
    for (unsigned plane = 0; plane < 3; ++plane) {
        unsigned type = lr->frame_restoration_type[plane];
        if (type == GST_AV1_FRAME_RESTORE_NONE)
            continue;
        unsigned size = lr->loop_restoration_size[plane];
        if (size < 32 || size > 256 || (size & (size - 1)))
            return -ENOTSUP;
        unsigned shift = 2 * plane;
        unsigned unit = __builtin_ctz(size) - 5;
        desc.lr_type |= type << shift;
        desc.lr_unit_size = (desc.lr_unit_size & ~(3u << shift)) | (unit << shift);
    }
    if (lf->loop_filter_delta_enabled && !h->allow_intrabc) {
        memcpy(desc.lf_ref_deltas, lf->loop_filter_ref_deltas, sizeof desc.lf_ref_deltas);
        memcpy(desc.lf_mode_deltas, lf->loop_filter_mode_deltas, sizeof desc.lf_mode_deltas);
    }
    if (desc.enable_cdef && !h->coded_lossless) {
        desc.cdef_damping_minus_3 = cdef->cdef_damping - 3;
        desc.cdef_bits = cdef->cdef_bits;
        for (unsigned i = 0; i < (1u << cdef->cdef_bits); ++i) {
            desc.cdef_y_pri_strength |= (uint32_t)cdef->cdef_y_pri_strength[i] << (i * 4);
            desc.cdef_uv_pri_strength |= (uint32_t)cdef->cdef_uv_pri_strength[i] << (i * 4);
            desc.cdef_y_sec_strength |= (uint32_t)(cdef->cdef_y_sec_strength[i] & 3) << (i * 2);
            desc.cdef_uv_sec_strength |= (uint32_t)(cdef->cdef_uv_sec_strength[i] & 3) << (i * 2);
        }
    }
    if (!(desc.cdef_y_pri_strength || desc.cdef_uv_pri_strength ||
          desc.cdef_y_sec_strength || desc.cdef_uv_sec_strength))
        desc.enable_cdef = 0;
    if (h->allow_intrabc) {
        for (unsigned i = 0; i < 7; ++i) {
            desc.ref_frame[i].info = desc.current_frame;
            desc.ref_frame[i].sf = (scale_factors_reference_s){ IDENTITY_SCALE, IDENTITY_SCALE };
        }
    }
    const typeof(h->segmentation_params) *seg = &h->segmentation_params;
    desc.segment_enabled = seg->segmentation_enabled;
    desc.segment_update_map = seg->segmentation_update_map;
    desc.segment_temporal_update = seg->segmentation_temporal_update;
    desc.last_active_segid = seg->last_active_seg_id;
    desc.segid_preskip = seg->seg_id_pre_skip;
    desc.prevsegid_flag = input->inter && seg->segmentation_enabled &&
        picture->primary_reference && input->frames[picture->primary_reference - 1].segment_source;
    for (unsigned i = 0; seg->segmentation_enabled && i < 8; ++i) {
        for (unsigned j = 0; j < 8; ++j)
            if (seg->feature_enabled[i][j])
                desc.segment_feature_data[i][j] = seg->feature_data[i][j];
        if (desc.segment_feature_data[i][0] < 0) {
            /* ALT_Q uses a magnitude and a separate per-segment sign bit. */
            desc.segment_quant_sign |= 1u << i;
            desc.segment_feature_data[i][0] = -desc.segment_feature_data[i][0];
        }
    }
    if (input->inter)
        bind_av1_references(picture, input, &desc);

    /* All C7B0 captures leave these CFB0 layout fields clear. */
    if (input->extended_setup) {
        desc.reserved_stat = input->depth == 8 ? 9 : 50;
        if (input->depth == 10 || input->inter)
            input->scratch[SETUP + 0x244] = 6;
    }

    /* Combined tile record used by the tested CFB0 firmware. */
    unsigned width_sb = (h->frame_width + sb - 1) / sb, height_sb = (TEST_HEIGHT + sb - 1) / sb;
    uint32_t end = picture->tile_bytes;
    AV1TileInfo_OLD tile = {
        .width_in_sb = width_sb, .height_in_sb = height_sb,
        .tile_end_b0 = end, .tile_end_b1 = end >> 8,
        .tile_end_b2 = end >> 16, .tile_end_b3 = end >> 24,
    };
    memcpy(input->scratch + TILE, &tile, sizeof tile);
    /* Each eight-dword reference entry starts with the six warp coefficients. */
    const uint32_t identity[8] = { [2] = WARP_IDENTITY_COEFF, [5] = WARP_IDENTITY_COEFF };
    for (unsigned i = 0; i < 7; ++i) {
        uint32_t model[8];
        memcpy(model, identity, sizeof model);
        if (!h->frame_is_intra) {
            memcpy(model, h->global_motion_params.gm_params[i + 1], 6 * sizeof *model);
            desc.ref_frame[i].wmtype = h->global_motion_params.gm_type[i + 1];
        }
        memcpy(input->scratch + GLOBAL_MODEL + i * sizeof identity, model, sizeof model);
    }
    memcpy(input->scratch + SETUP, &desc, sizeof desc);
    memset(input->scratch + STREAM, 0, 16);
    memcpy(input->scratch + STREAM, picture->tile, picture->tile_bytes);
    input->cdf_category = picture->input_cdf.default_category;
    input->prepared = true;
    return 0;
}

static int load_keyframe(const char *dir, const char *sample, uint8_t *scratch, unsigned depth,
                         bool extended_setup)
{
    FILE *file = fixture_open(dir, sample);
    if (!file)
        return -errno;
    struct av1_picture_input input = { .scratch = scratch, .depth = depth, .extended_setup = extended_setup };
    int rc = av1_read_ivf(file, prepare_picture, &input);
    fclose(file);
    if (rc || !input.prepared)
        return rc ? rc : -EINVAL;
    return read_fixture(dir, input.cdf_category == 2 ? "av1-key.cdf" : "av1-default-q3.cdf", scratch + CDF_READ, CDF_BYTES);
}

struct av1_plan {
    unsigned coded, displays, existing, inherited;
};

static int count_picture(const struct av1_stream_picture *picture, void *opaque)
{
    struct av1_plan *plan = opaque;
    plan->coded += picture->tile != NULL;
    plan->displays += picture->display != 0;
    plan->existing += picture->header->show_existing_frame != 0;
    plan->inherited += picture->primary_reference != 0;
    return 0;
}

int av1_check_plan(const char *dir, unsigned depth)
{
    FILE *file = fixture_open(dir, depth == 10 ? "av1-inter-10bit.ivf" : "av1-inter-8bit.ivf");
    if (!file)
        return -errno;
    struct av1_plan plan = {0};
    int rc = av1_read_ivf(file, count_picture, &plan);
    fclose(file);
    if (!rc)
        printf("  AV1 %u-bit stream plan PASS coded=%u display=%u show-existing=%u inherited-CDF=%u\n",
               depth, plan.coded, plan.displays, plan.existing, plan.inherited);
    return rc;
}

static int submit_picture(struct channel *c, uint64_t scratch, const struct av1_bindings *bind,
                          unsigned bytes_per_sample, unsigned fence)
{
    uint64_t uv = TEST_UV_OFFSET * bytes_per_sample;
    uint64_t display = bind->display ? bind->display : bind->dest;
    enum {
        CONTROL = DRF_DEF(C9B0, _SET_CONTROL_PARAMS, _CODEC_TYPE, _AV1) |
                  DRF_NUM(C9B0, _SET_CONTROL_PARAMS, _GPTIMER_ON, 1) |
                  DRF_NUM(C9B0, _SET_CONTROL_PARAMS, _ERR_CONCEAL_ON, 1) |
                  DRF_NUM(C9B0, _SET_CONTROL_PARAMS, _MBTIMER_ON, 1) |
                  DRF_NUM(C9B0, _SET_CONTROL_PARAMS, _EVENT_TRACE_LOGGING_ON, 1) |
                  DRF_DEF(C9B0, _SET_CONTROL_PARAMS, _TESTRUN_ENV, _PROD_RUN),
    };
    _Static_assert(CONTROL == 0x5205a, "captured AV1 control word");
#define METHOD(method, data) { method, (data), NVDEC_WORD }
#define ADDRESS(method, va) { method, (va), NVDEC_ADDRESS }
#define PLANE_PAIR(n, va) ADDRESS(NVC9B0_SET_PICTURE_LUMA_OFFSET##n, va), \
                          ADDRESS(NVC9B0_SET_PICTURE_CHROMA_OFFSET##n, (va) + uv)
    /* C7B0 only binds display planes for film grain. */
    bool bind_display = bind->display || c->video.wide_addresses;
    const struct nvdec_method methods[] = {
        METHOD(NVC9B0_SET_APPLICATION_ID, AV1_APPLICATION),
        METHOD(NVC9B0_SET_CONTROL_PARAMS, CONTROL),
        ADDRESS(NVC9B0_SET_DRV_PIC_SETUP_OFFSET, scratch + SETUP),
        ADDRESS(NVC9B0_SET_IN_BUF_BASE_OFFSET, scratch + STREAM),
        PLANE_PAIR(0, bind->refs[0]), PLANE_PAIR(1, bind->refs[1]),
        PLANE_PAIR(2, bind->refs[2]), PLANE_PAIR(3, bind->refs[3]),
        PLANE_PAIR(4, bind->refs[4]), PLANE_PAIR(5, bind->refs[5]), PLANE_PAIR(6, bind->refs[6]),
        ADDRESS(NVC9B0_SET_COLOC_DATA_OFFSET, scratch + COLOC),
        ADDRESS(NVC9B0_SET_NVDEC_STATUS_OFFSET, scratch + STATUS),
        METHOD(NVC9B0_SET_PICTURE_INDEX, 0),
        ADDRESS(NVC9B0_SET_TILE_SIZE_BUF_OFFSET, scratch + TILE),
        ADDRESS(NVC9B0_AV1_SET_GLOBAL_MODEL_BUF_OFFSET, scratch + GLOBAL_MODEL),
        ADDRESS(NVC9B0_AV1_SET_FILM_GRAIN_BUF_OFFSET, scratch + FILM_GRAIN),
        ADDRESS(NVC9B0_AV1_SET_SEGMENT_READ_BUF_OFFSET, bind->segment_read),
        ADDRESS(NVC9B0_AV1_SET_SEGMENT_WRITE_BUF_OFFSET, bind->segment_write),
        ADDRESS(NVC9B0_AV1_SET_COL_MV0_READ_BUF_OFFSET, bind->mv_read[0]),
        ADDRESS(NVC9B0_AV1_SET_COL_MV1_READ_BUF_OFFSET, bind->mv_read[1]),
        ADDRESS(NVC9B0_AV1_SET_COL_MV2_READ_BUF_OFFSET, bind->mv_read[2]),
        ADDRESS(NVC9B0_AV1_SET_COL_MVWRITE_BUF_OFFSET, bind->mv_write),
        ADDRESS(NVC9B0_SET_FILTER_BUFFER_OFFSET, scratch + FILTER),
        ADDRESS(NVC9B0_SET_INTRA_TOP_BUF_OFFSET, scratch + INTRA_TOP),
        ADDRESS(NVC9B0_AV1_SET_PROB_TAB_READ_BUF_OFFSET, bind->cdf_read),
        ADDRESS(NVC9B0_AV1_SET_PROB_TAB_WRITE_BUF_OFFSET, bind->cdf_write),
        /* Captured method with no public C9B0 name. */
        { 0x4dc, scratch + FILTER_UNKNOWN, c->video.scratch_4dc ? NVDEC_ADDRESS : NVDEC_SKIP },
        PLANE_PAIR(8, bind->dest),
        { NVC9B0_SET_DISPLAY_BUF_LUMA_OFFSET, display, bind_display ? NVDEC_ADDRESS : NVDEC_SKIP },
        { NVC9B0_SET_DISPLAY_BUF_CHROMA_OFFSET, display + uv, bind_display ? NVDEC_ADDRESS : NVDEC_SKIP },
        METHOD(NVC9B0_EXECUTE, DRF_DEF(C9B0, _EXECUTE, _NOTIFY, _DISABLE)),
    };
#undef PLANE_PAIR
#undef ADDRESS
#undef METHOD
    size_t count = sizeof methods / sizeof *methods;
    uint32_t words[PB_PICTURE_BYTES / sizeof(uint32_t)];
    int n = nvdec_encode(&c->video, words, sizeof words / sizeof *words, methods, count);
    return n < 0 ? n : channel_submit_picture(c, words, n, fence);
}

#define CHECK(expr, label) do { result->step = (label); rc = (expr); if (rc) goto done; } while (0)

/* Keep the decoded planes in exportable VRAM. Round the allocation, not
 * the pitch or UV offset, to the same boundary as the VP9 EGL path. */
static size_t surface_size(unsigned depth)
{
    return (TEST_SURFACE_BYTES * (depth == 10 ? 2 : 1) + 0xffffu) & ~0xffffu;
}

static int allocate_surface(struct channel *c, unsigned index, unsigned depth, uint64_t *va)
{
    size_t bytes = surface_size(depth);
    NvHandle handle = H_DEST + index;
    int rc = dmabuf_alloc_vram(c->rm, handle, bytes);
    return rc ? rc : channel_map(c, handle, bytes, DMA_DEFER_TLB | DMA_4KB, va);
}

static int open_display(struct dmabuf_display **out, struct channel *c, unsigned depth,
                        unsigned count, struct decode_result *result)
{
    return dmabuf_display_open(out, c, TEST_WIDTH, TEST_HEIGHT, TEST_UV_OFFSET * (depth == 10 ? 2 : 1),
                               depth, count, surface_size(depth), &result->display_native_modifier, true, false);
}

int av1_test(struct channel *c, const char *dir, const char *sample, const char *reference,
             unsigned depth, struct decode_result *result)
{
    result->step = "open AV1 reference";
    const unsigned bytes_per_sample = depth == 10 ? 2 : 1;
    FILE *expected = fixture_open(dir, reference);
    if (!expected)
        return -errno;
    rm_mapping scratch = {0};
    struct dmabuf_display *display = NULL;
    uint64_t scratch_va, dest_va;
    int rc;
    CHECK(channel_sysmem(c, H_SCRATCH, SCRATCH_BYTES, &scratch), "allocate AV1 scratch");
    memset(scratch.ptr, 0, SCRATCH_BYTES);
    CHECK(load_keyframe(dir, sample, scratch.ptr, depth, c->video.extended_setup), "prepare AV1 keyframe");
    CHECK(channel_map(c, H_SCRATCH, SCRATCH_BYTES, DMA_4KB | DMA_COHERENT, &scratch_va), "map AV1 scratch");
    CHECK(open_display(&display, c, depth, 1, result), "open AV1 EGL renderer");
    CHECK(allocate_surface(c, 0, depth, &dest_va), "allocate AV1 surface");
    CHECK(channel_invalidate(c), "invalidate AV1 GPU TLB");
    struct av1_bindings bind = {
        .dest = dest_va, .segment_read = scratch_va + COLOC, .segment_write = scratch_va + SEGMENT_WRITE,
        .mv_read = { scratch_va + COLOC, scratch_va + COLOC, scratch_va + COLOC },
        .mv_write = scratch_va + COLOC, .cdf_read = scratch_va + CDF_READ, .cdf_write = scratch_va + CDF_WRITE,
    };
    for (unsigned i = 0; i < 7; ++i)
        bind.refs[i] = dest_va;
    CHECK(submit_picture(c, scratch_va, &bind, bytes_per_sample, 1), "submit/wait AV1 keyframe");
    rc = dmabuf_display_compare(display, 0, H_DEST, expected, result);
    if (rc)
        goto done;
    CHECK(fgetc(expected) != EOF || ferror(expected) ? -EIO : 0, "check reference frame count");
done:
    fclose(expected);
    if (scratch.base)
        munmap(scratch.base, scratch.maplen);
    dmabuf_display_close(display);
    return rc;
}

struct av1_inter_run {
    struct channel *channel;
    rm_mapping scratch;
    uint64_t scratch_va;
    struct av1_reconstruction frames[MAX_RECONSTRUCTIONS];
    FILE *expected, *expected_clean;
    struct dmabuf_display *display;
    struct decode_result clean;
    struct decode_result *result;
    unsigned depth, coded;
};

static int decode_inter_picture(const struct av1_stream_picture *picture, void *opaque)
{
    struct av1_inter_run *run = opaque;
    struct decode_result *result = run->result;
    unsigned id = picture->reconstruction;
    unsigned bytes_per_sample = run->depth == 10 ? 2 : 1;
    if (!id || id > MAX_RECONSTRUCTIONS)
        return -ENOTSUP;
    struct av1_reconstruction *frame = &run->frames[id - 1];
    uint64_t base = run->scratch_va;
    int rc = 0;
    if (picture->tile) {
        if (id != run->coded + 1)
            return -EINVAL;
        const typeof(picture->header->segmentation_params) *seg = &picture->header->segmentation_params;
        unsigned previous_segment = picture->primary_reference ?
            run->frames[picture->primary_reference - 1].segment_source : 0;
        /* Temporal updates read the primary reference's retained map and
         * write a new map owned by this reconstruction. */
        frame->segment_source = seg->segmentation_enabled ?
            (seg->segmentation_update_map ? id : previous_segment) : 0;
        frame->temporal_segment_update = frame->segment_source == id &&
            seg->segmentation_temporal_update && previous_segment;
        frame->chained_segment_update = frame->temporal_segment_update &&
            run->frames[previous_segment - 1].temporal_segment_update;
        struct av1_bindings bind = {
            .segment_read = previous_segment ? av1_aux(base, previous_segment, AUX_SEGMENT) : base + COLOC,
            .segment_write = av1_aux(base, id, AUX_SEGMENT),
            .mv_read = { base + COLOC, base + COLOC, base + COLOC },
            .mv_write = av1_aux(base, id, AUX_MV),
            .cdf_read = picture->input_cdf.reconstruction ?
                av1_aux(base, picture->input_cdf.reconstruction, AUX_CDF) :
                base + CDF_READ + (picture->input_cdf.default_category == 3 ? CDF_BYTES : 0),
            .cdf_write = av1_aux(base, id, AUX_CDF),
        };
        if (picture->header->film_grain_params.apply_grain) {
            frame->grain = true;
            frame->grain_overlap = picture->header->film_grain_params.overlap_flag;
            result->step = "allocate AV1 film grain display surface";
            rc = allocate_surface(run->channel, MAX_RECONSTRUCTIONS + id - 1, run->depth, &bind.display);
            if (rc)
                return rc;
            rc = channel_invalidate(run->channel);
            if (rc)
                return rc;
        }
        struct av1_picture_input input = {
            .scratch = run->scratch.ptr, .depth = run->depth, .inter = true,
            .extended_setup = run->channel->video.extended_setup,
            .frames = run->frames, .bindings = &bind, .scratch_va = base,
        };
        memset(input.scratch + SETUP, 0, STATUS - SETUP + 256);
        result->step = "generate AV1 picture descriptor";
        rc = prepare_picture(picture, &input);
        if (rc)
            return rc;
        result->step = "submit/wait AV1 picture";
        rc = submit_picture(run->channel, base, &bind, bytes_per_sample, id);
        if (rc)
            return rc;
        frame->loop_restoration = picture->header->loop_restoration_params.uses_lr;
        frame->superres = picture->header->use_superres;
        result->segment_maps_written += frame->segment_source == id;
        run->coded = id;
    }
    if (picture->display) {
        if (id > run->coded || picture->display != result->frames + 1)
            return -EINVAL;
        /* Cache EGL images by reconstruction, including show_existing_frame.
         * Grain outputs occupy a disjoint range from the prediction surfaces. */
        unsigned index = id - 1 + (frame->grain ? MAX_RECONSTRUCTIONS : 0);
        rc = dmabuf_display_compare(run->display, index, H_DEST + index, run->expected, result);
        if (!rc) {
            result->displayed_segment_map_reuses += frame->segment_source && frame->segment_source != id;
            result->displayed_temporal_updates += frame->temporal_segment_update;
            result->displayed_chained_temporal_updates += frame->chained_segment_update;
            result->displayed_restored_frames += frame->loop_restoration;
            result->displayed_restored_inter_frames += frame->loop_restoration && !frame->intra;
            result->displayed_superres_frames += frame->superres;
            result->displayed_superres_inter_frames += frame->superres && !frame->intra;
            result->displayed_grain_frames += frame->grain;
            result->displayed_grain_existing += frame->grain && !picture->tile;
            result->displayed_grain_overlap += frame->grain_overlap;
        }
        if (!rc && run->expected_clean) {
            result->step = "compare grain-free AV1 reconstruction";
            rc = dmabuf_display_compare(run->display, id - 1, H_DEST + id - 1,
                                        run->expected_clean, &run->clean);
            if (rc)
                result->step = run->clean.step;
            result->clean_frames = run->clean.frames;
            result->clean_imports = run->clean.display_imports;
            result->clean_different = run->clean.different;
        }
    }
    return rc;
}

int av1_test_inter(struct channel *c, const char *dir, const char *sample, const char *reference,
                   const char *clean_reference, unsigned depth, struct decode_result *result)
{
    struct av1_inter_run run = { .channel = c, .depth = depth, .result = result };
    result->step = "open AV1 reference";
    run.expected = fixture_open(dir, reference);
    if (!run.expected)
        return -errno;
    int rc = 0;
    FILE *input = fixture_open(dir, sample);
    CHECK(input ? 0 : -errno, "open fixture");
    if (clean_reference) {
        run.expected_clean = fixture_open(dir, clean_reference);
        CHECK(run.expected_clean ? 0 : -errno, "open grain-free AV1 reference");
    }
    CHECK(channel_sysmem(c, H_SCRATCH, AV1_AUX_END, &run.scratch), "allocate AV1 scratch/state");
    memset(run.scratch.ptr, 0, AV1_AUX_END);
    CHECK(read_fixture(dir, "av1-key.cdf", (char *)run.scratch.ptr + CDF_READ, CDF_BYTES),
          "prepare AV1 CDF seed");
    CHECK(read_fixture(dir, "av1-default-q3.cdf", (char *)run.scratch.ptr + CDF_READ + CDF_BYTES, CDF_BYTES),
          "prepare AV1 CDF seed");
    CHECK(channel_map(c, H_SCRATCH, AV1_AUX_END, DMA_4KB | DMA_COHERENT, &run.scratch_va),
          "map AV1 scratch/state");
    CHECK(open_display(&run.display, c, depth, 2 * MAX_RECONSTRUCTIONS, result), "open AV1 EGL renderer");
    /* Keep every reconstruction and its auxiliary state for these short fixtures.
     * Slot refreshes and show_existing_frame can refer to older surfaces. */
    for (unsigned i = 0; i < MAX_RECONSTRUCTIONS; ++i)
        CHECK(allocate_surface(c, i, depth, &run.frames[i].va), "allocate AV1 reconstruction");
    CHECK(channel_invalidate(c), "invalidate AV1 GPU TLB");
    rc = av1_read_ivf(input, decode_inter_picture, &run);
    if (rc)
        goto done;
    CHECK(fgetc(run.expected) != EOF || ferror(run.expected) ? -EIO : 0, "check reference frame count");
    if (run.expected_clean) {
        CHECK(fgetc(run.expected_clean) != EOF || ferror(run.expected_clean) ? -EIO : 0,
              "check grain-free reference frame count");
        CHECK(run.clean.different ? -EILSEQ : 0, "grain-free AV1 pixel comparison");
    }
done:
    if (input)
        fclose(input);
    fclose(run.expected);
    if (run.expected_clean)
        fclose(run.expected_clean);
    dmabuf_display_close(run.display);
    if (run.scratch.base)
        munmap(run.scratch.base, run.scratch.maplen);
    return rc;
}
