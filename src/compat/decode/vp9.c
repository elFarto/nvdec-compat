#include "codec.h"
#include "vp9_probs.h"
#include "dmabuf.h"
#include "dmabuf_display.h"

#define GST_USE_UNSTABLE_API
#include <gst/codecparsers/gstvp9parser.h>

#include <errno.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

enum {
    /* CFB0 firmware indexes five 0xf00-byte probability slots from one base.
     * Its working table and counters must alias the matching method bindings. */
    PARSER_SETUP = 0x900, PARSER_PROBS = 0x40000,
    PARSER_DEFAULTS = PARSER_PROBS + 0x3c00, PARSER_WORKING = PARSER_PROBS + 0x4b00,
    PARSER_COUNTS = PARSER_PROBS + 0x5a00, PARSER_PREVIOUS = PARSER_PROBS + 0x8e00,
    PARSER_BSD_CONTROL = 0x48, PARSER_FILTER_ABOVE = 0x4e, PARSER_EXTENSION = 0x41,
    /* Observed reserved5 values for native sampling on GB205. */
    NATIVE_16BIT_LAYOUT = 2,
    H_SCRATCH = 0x70, H_DEST,
    SETUP = 0, TILE = 0x200, PROBS = 0x1000, COUNTS = 0x2000, STATUS = 0x6000,
    SEGMENT_MAP_BYTES = 0x8000, SEGMENT_MAP0 = 0x8000, SEGMENT_MAP1 = SEGMENT_MAP0 + SEGMENT_MAP_BYTES,
    MV_READ = 0x100000, MV_WRITE = 0x200000,
    SCRATCH_4DC = 0x300000, INTRA_TOP = 0x310000, STREAM = 0x320000, STREAM_CAPACITY = 0x100000,
    FILTER = STREAM + STREAM_CAPACITY, SCRATCH_BYTES = FILTER + 0xcba000,
    /* Filter-region offsets and descriptor extension observed on CFB0 at 640×360. */
    BSD_CONTROL_OFFSET = 0xba00, FILTER_ABOVE_OFFSET = 0xc980,
    SETUP_EXTENSION_OFFSET = 0x108,
    /* CFB0 surface selectors observed in reserved1[2]. */
    NV12_SURFACE_SELECTOR = 0, P010_SURFACE_SELECTOR = 3, P012_SURFACE_SELECTOR = 6,
};

_Static_assert(sizeof(nvdec_vp9_pic_s) == 0x100, "VP9 descriptor ABI");
_Static_assert(sizeof(nvdec_vp9EntropyProbs_t) <= COUNTS - PROBS, "VP9 probability scratch");
_Static_assert(sizeof(nvdec_vp9EntropyCounts_t) <= STATUS - COUNTS, "VP9 counter scratch");

enum { VP9_CONTEXTS = 4, VP9_REFS = 8, MAX_RECONSTRUCTIONS = 32 };

struct vp9_run {
    struct channel *channel;
    struct dmabuf_display *display;
    size_t surface_bytes;
    GstVp9Parser *parser;
    FILE *expected;
    struct decode_result *result;
    rm_mapping scratch, surfaces[MAX_RECONSTRUCTIONS];
    uint64_t scratch_va, va[MAX_RECONSTRUCTIONS];
    bool hidden[MAX_RECONSTRUCTIONS], tile_grid[MAX_RECONSTRUCTIONS];
    unsigned slots[VP9_REFS], decoded, depth, surface_selector;
    enum vp9_native_mode native_mode;
    bool firmware_parser;
    bool previous_key, previous_show;
    int8_t ref_deltas[4], mode_deltas[2];
    struct {
        GstVp9SegmentationInfoData features[GST_VP9_MAX_SEGMENTS];
        uint8_t tree[GST_VP9_SEG_TREE_PROBS], prediction[GST_VP9_PREDICTION_PROBS];
        bool absolute, map_in_second_buffer, map_written;
    } segmentation;
    nvdec_vp9EntropyProbs_t contexts[VP9_CONTEXTS];
    bool adapted[VP9_CONTEXTS];
};

struct vp9_tile_geometry {
    uint16_t width_sb, height_sb;
};

static int prepare_tiles(struct vp9_tile_geometry *geometry, const GstVp9FrameHdr *header,
                         const uint8_t *payload, size_t bytes)
{
    if ((unsigned)header->log2_tile_columns > 6 || (unsigned)header->log2_tile_rows > 2)
        return -EINVAL;
    unsigned cols = 1u << header->log2_tile_columns, rows = 1u << header->log2_tile_rows;
    unsigned width_sb = (header->width + 63) / 64, height_sb = (header->height + 63) / 64;
    if (cols > width_sb || rows > height_sb)
        return -EINVAL;

    /* The hardware reads the VP9 tile payload in its original row-major
     * order, with big-endian lengths before all tiles except the last. */
    for (unsigned i = 1; i < rows * cols; ++i) {
        if (bytes < 4)
            return -EINVAL;
        uint32_t count = GST_READ_UINT32_BE(payload);
        if (!count || count > bytes - 4)
            return -EINVAL;
        payload += 4 + count;
        bytes -= 4 + count;
    }
    if (!bytes)
        return -EINVAL;

    if (cols == 1 && rows == 1) {
        *geometry = (struct vp9_tile_geometry){ width_sb, height_sb };
        return 0;
    }

    /* The captured CFB0 geometry table repeats its first column and row
     * at the right and bottom edges. Each entry is two little-endian u16s. */
    for (unsigned y = 0; y <= rows; ++y) {
        unsigned row = y % rows;
        unsigned height = (row + 1) * height_sb / rows - row * height_sb / rows;
        for (unsigned x = 0; x <= cols; ++x) {
            unsigned col = x % cols;
            unsigned width = (col + 1) * width_sb / cols - col * width_sb / cols;
            *geometry++ = (struct vp9_tile_geometry){ width, height };
        }
    }
    return 0;
}

_Static_assert((64 + 1) * (4 + 1) * sizeof(struct vp9_tile_geometry) <= PARSER_SETUP - TILE, "VP9 tile scratch");

static void prepare_segmentation(struct vp9_run *run, const GstVp9SegmentationInfo *seg,
                                 nvdec_vp9_pic_s *desc, nvdec_vp9EntropyProbs_t *probs)
{
    if (!seg->enabled)
        return;
    if (seg->update_data) {
        memcpy(run->segmentation.features, seg->data, sizeof run->segmentation.features);
        run->segmentation.absolute = seg->abs_delta;
    }
    if (seg->update_map) {
        for (unsigned i = 0; i < GST_VP9_SEG_TREE_PROBS; ++i)
            run->segmentation.tree[i] = seg->update_tree_probs[i] ? seg->tree_probs[i] : 255;
        if (seg->temporal_update)
            for (unsigned i = 0; i < GST_VP9_PREDICTION_PROBS; ++i)
                run->segmentation.prediction[i] = seg->update_pred_probs[i] ? seg->pred_probs[i] : 255;
    }
    desc->segmentEnabled = 1;
    desc->segmentMapUpdate = seg->update_map;
    desc->segmentMapTemporalUpdate = seg->update_map && seg->temporal_update;
    desc->segmentFeatureMode = run->segmentation.absolute;
    for (unsigned i = 0; i < GST_VP9_MAX_SEGMENTS; ++i) {
        const GstVp9SegmentationInfoData *feature = &run->segmentation.features[i];
        const uint8_t enabled[] = {feature->alternate_quantizer_enabled, feature->alternate_loop_filter_enabled,
                                  feature->reference_frame_enabled, feature->reference_skip};
        const short values[] = {feature->alternate_quantizer, feature->alternate_loop_filter,
                                feature->reference_frame, 0};
        memcpy(desc->segmentFeatureEnable[i], enabled, sizeof enabled);
        memcpy(desc->segmentFeatureData[i], values, sizeof values);
    }
    memcpy(probs->mb_segment_tree_probs, run->segmentation.tree, sizeof run->segmentation.tree);
    memcpy(probs->segment_pred_probs, run->segmentation.prediction, sizeof run->segmentation.prediction);
}

/* CFB0 parser setup prefix observed in Vulkan Video submissions. */
struct vp9_parser_setup {
    uint32_t compressed_bytes, uncompressed_bytes;
    uint32_t reserved[2], flags;
};

_Static_assert(PARSER_SETUP + sizeof(struct vp9_parser_setup) <= PROBS, "VP9 parser setup");
_Static_assert(PARSER_COUNTS + sizeof(nvdec_vp9EntropyCounts_t) <= PARSER_PREVIOUS, "VP9 parser counters");

static int prepare_picture(struct vp9_run *run, const GstVp9FrameHdr *header, const uint8_t *packet,
                           uint32_t bytes, const nvdec_vp9EntropyProbs_t *saved, nvdec_vp9_pic_s *desc)
{
    uint32_t first_partition = header->frame_header_length_in_bytes;
    if (first_partition >= bytes || header->first_partition_size >= bytes - first_partition)
        return -EINVAL;
    uint32_t payload = first_partition + header->first_partition_size;
    uint8_t *scratch = run->scratch.ptr;
    int rc = prepare_tiles((void *)(scratch + TILE), header, packet + payload, bytes - payload);
    if (rc)
        return rc;

    *desc = (nvdec_vp9_pic_s){
        .stream_len = bytes,
        .tileformat = 1, /* KBL */
        .gob_height = 0,
        .reserved1 = { 0, 0, run->surface_selector },
        .Vp9BsdCtrlOffset = BSD_CONTROL_OFFSET,
        .width = header->width, .height = header->height,
        .framestride = { TEST_WIDTH, TEST_WIDTH }, /* Pitch in samples on this ABI. */
        .keyFrame = header->frame_type == GST_VP9_KEY_FRAME,
        .prevIsKeyFrame = run->previous_key,
        .prevShowFrame = run->previous_show,
        .intraOnly = header->intra_only,
        .log2_tile_columns = header->log2_tile_columns,
        .log2_tile_rows = header->log2_tile_rows,
        .allow_high_precision_mv = header->allow_high_precision_mv,
        .mcomp_filter_type = header->mcomp_filter_type,
        .errorResilient = header->error_resilient_mode,
        .loopFilterLevel = header->loopfilter.filter_level,
        .loopFilterSharpness = header->loopfilter.sharpness_level,
        .qpYAc = header->quant_indices.y_ac_qi,
        .qpYDc = header->quant_indices.y_dc_delta,
        .qpChAc = header->quant_indices.uv_ac_delta,
        .qpChDc = header->quant_indices.uv_dc_delta,
        .lossless = header->lossless_flag,
        .modeRefLfEnabled = header->loopfilter.mode_ref_delta_enabled,
        .v1 = { .Vp9FltAboveOffset = FILTER_ABOVE_OFFSET, .bit_depth = run->depth },
    };
    memcpy(desc->mbRefLfDelta, run->ref_deltas, sizeof desc->mbRefLfDelta);
    memcpy(desc->mbModeLfDelta, run->mode_deltas, sizeof desc->mbModeLfDelta);
    if (!desc->keyFrame && !desc->intraOnly) {
        desc->ref0_width = desc->ref1_width = desc->ref2_width = TEST_WIDTH;
        desc->ref0_height = desc->ref1_height = desc->ref2_height = TEST_HEIGHT;
        for (unsigned i = 0; i < 2; ++i)
            desc->ref0_stride[i] = desc->ref1_stride[i] = desc->ref2_stride[i] = TEST_WIDTH;
        for (unsigned i = 0; i < 3; ++i)
            desc->refFrameSignBias[i + 1] = header->ref_frame_sign_bias[i];
    }
    if (run->native_mode != VP9_NATIVE_OFF)
        desc->reserved5 = run->depth == 8 ? run->channel->video.native_nv12 :
                          run->channel->video.extended_setup ? NATIVE_16BIT_LAYOUT : 0;

    nvdec_vp9EntropyProbs_t *probs = (void *)(scratch + PROBS);
    unsigned skip = payload;
    if (run->firmware_parser) {
        skip = run->native_mode == VP9_NATIVE_OMIT ? first_partition : 0;
        struct vp9_parser_setup *parser = (void *)(scratch + PARSER_SETUP);
        *parser = (struct vp9_parser_setup){
            .compressed_bytes = header->first_partition_size,
            .uncompressed_bytes = first_partition - skip,
            .flags = 0x40, /* Captured value. Individual bits are undocumented. */
        };
        desc->stream_len = (bytes - skip + 255u) & ~255u;
        desc->resolutionChange = !run->decoded;
        desc->Vp9BsdCtrlOffset = PARSER_BSD_CONTROL;
        desc->v1.Vp9FltAboveOffset = PARSER_FILTER_ABOVE;
    } else {
        *probs = *saved;
        rc = vp9_update_probabilities(probs, packet + first_partition, header->first_partition_size, desc);
        if (rc)
            return rc;
        memset(scratch + COUNTS, 0, STATUS - COUNTS);
    }
    prepare_segmentation(run, &header->segmentation, desc, probs);
    memset(scratch + STATUS, 0, sizeof(nvdec_status_s));
    memcpy(scratch + SETUP, desc, sizeof *desc);
    scratch[SETUP_EXTENSION_OFFSET] = run->firmware_parser ? PARSER_EXTENSION :
                                      run->channel->video.vp9_extension;
    /* Application 9 starts at the tiles but counts both headers in stream_len. */
    unsigned copied = bytes - skip;
    memcpy(scratch + STREAM, packet + skip, copied);
    memset(scratch + STREAM + copied, 0, desc->stream_len - copied);
    if (run->native_mode == VP9_NATIVE_ZERO)
        memset(scratch + STREAM, 0, first_partition);
    return 0;
}

static int submit_picture(struct vp9_run *run, uint64_t dest, const uint64_t refs[3], unsigned fence)
{
    struct channel *channel = run->channel;
    uint64_t scratch = run->scratch_va;
    unsigned uv_offset = TEST_UV_OFFSET * (run->depth > GST_VP9_BIT_DEPTH_8 ? 2 : 1);
    enum {
        COMMON_CONTROL =
                  DRF_NUM(C9B0, _SET_CONTROL_PARAMS, _GPTIMER_ON, 1) |
                  DRF_NUM(C9B0, _SET_CONTROL_PARAMS, _ERR_CONCEAL_ON, 1) |
                  DRF_NUM(C9B0, _SET_CONTROL_PARAMS, _MBTIMER_ON, 1),
        /* Application 0x11 uses low nibble 1 in the captured control word. */
        PARSER_CONTROL = COMMON_CONTROL | DRF_NUM(C9B0, _SET_CONTROL_PARAMS, _CODEC_TYPE, 1),
        CONTROL = COMMON_CONTROL | DRF_DEF(C9B0, _SET_CONTROL_PARAMS, _CODEC_TYPE, _VP9) |
                  DRF_NUM(C9B0, _SET_CONTROL_PARAMS, _EVENT_TRACE_LOGGING_ON, 1),
    };
    uint64_t mv_read = scratch + (fence & 1 ? MV_READ : MV_WRITE);
    uint64_t mv_write = scratch + (fence & 1 ? MV_WRITE : MV_READ);
    uint64_t segment_read = scratch + (run->segmentation.map_in_second_buffer ? SEGMENT_MAP1 : SEGMENT_MAP0);
    uint64_t segment_write = scratch + (run->segmentation.map_in_second_buffer ? SEGMENT_MAP0 : SEGMENT_MAP1);
    struct binding { uint32_t method; uint64_t va; };
    const struct binding bindings[] = {
        { NVC9B0_SET_DRV_PIC_SETUP_OFFSET, scratch + SETUP },
        { NVC9B0_SET_IN_BUF_BASE_OFFSET, scratch + STREAM },
        { NVC9B0_VP9_SET_TILE_SIZE_BUF_OFFSET, scratch + TILE },
        { NVC9B0_VP9_SET_PROB_TAB_BUF_OFFSET, scratch + (run->firmware_parser ? PARSER_WORKING : PROBS) },
        { NVC9B0_VP9_SET_CTX_COUNTER_BUF_OFFSET, scratch + (run->firmware_parser ? PARSER_COUNTS : COUNTS) },
        { NVC9B0_VP9_SET_SEGMENT_READ_BUF_OFFSET, segment_read },
        { NVC9B0_VP9_SET_SEGMENT_WRITE_BUF_OFFSET, segment_write },
        { NVC9B0_VP9_SET_COL_MVREAD_BUF_OFFSET, mv_read },
        { NVC9B0_VP9_SET_COL_MVWRITE_BUF_OFFSET, mv_write },
        { NVC9B0_VP9_SET_FILTER_BUFFER_OFFSET, scratch + FILTER },
        /* The C2B0 capture omits both scratch bindings. */
        { 0x4dc, channel->video.scratch_4dc ? scratch + SCRATCH_4DC : 0 },
        { NVC9B0_SET_INTRA_TOP_BUF_OFFSET, channel->video.intra_top ? scratch + INTRA_TOP : 0 },
        { NVC9B0_SET_NVDEC_STATUS_OFFSET, scratch + STATUS },
        { NVC9B0_SET_PICTURE_LUMA_OFFSET3, dest },
        { NVC9B0_SET_PICTURE_CHROMA_OFFSET3, dest + uv_offset },
        { NVC9B0_SET_PICTURE_LUMA_OFFSET0, refs[0] },
        { NVC9B0_SET_PICTURE_CHROMA_OFFSET0, refs[0] + uv_offset },
        { NVC9B0_SET_PICTURE_LUMA_OFFSET1, refs[1] },
        { NVC9B0_SET_PICTURE_CHROMA_OFFSET1, refs[1] + uv_offset },
        { NVC9B0_SET_PICTURE_LUMA_OFFSET2, refs[2] },
        { NVC9B0_SET_PICTURE_CHROMA_OFFSET2, refs[2] + uv_offset },
    };
#define METHOD(method, word) PB_INC(SUBCH_NVDEC, method, 1), (word)
#define ADDRESS(method, va) ((NVC46F_DMA_NONINCR_OPCODE_VALUE << 29) | (2u << 16) | (SUBCH_NVDEC << 13) | ((method) >> 2)), (uint32_t)((va) >> 8), (uint32_t)((va) >> 40)
    const uint32_t parser_methods[] = {
        METHOD(NVC9B0_SET_APPLICATION_ID, NVC9B0_SET_APPLICATION_ID_ID_VP9_WITH_PARSER),
        METHOD(NVC9B0_SET_PICTURE_INDEX, fence - 1),
        ADDRESS(NVC9B0_VP9_PARSER_SET_PIC_SETUP_OFFSET, scratch + PARSER_SETUP),
        ADDRESS(NVC9B0_VP9_PARSER_SET_PREV_PIC_SETUP_OFFSET, scratch + PARSER_PREVIOUS),
        ADDRESS(NVC9B0_VP9_PARSER_SET_PROB_TAB_BUF_OFFSET, scratch + PARSER_PROBS),
        METHOD(NVC9B0_SET_CONTROL_PARAMS, PARSER_CONTROL),
    };
    const uint32_t host_methods[] = {
        METHOD(NVC9B0_SET_APPLICATION_ID, NVC9B0_SET_APPLICATION_ID_ID_VP9),
        METHOD(NVC9B0_SET_CONTROL_PARAMS, CONTROL),
    };
    const uint32_t execute[] = {
        METHOD(NVC9B0_EXECUTE, DRF_DEF(C9B0, _EXECUTE, _NOTIFY, _DISABLE) |
                               DRF_NUM(C9B0, _EXECUTE, _AWAKEN, !run->firmware_parser)),
    };
    uint32_t words[(sizeof parser_methods + sizeof execute) / sizeof(uint32_t) +
                   3 * (sizeof bindings / sizeof *bindings)];
    _Static_assert(sizeof words <= PB_PICTURE_BYTES, "VP9 command slot");
    size_t prefix = run->firmware_parser ? sizeof parser_methods : sizeof host_methods;
    memcpy(words, run->firmware_parser ? parser_methods : host_methods, prefix);
    size_t count = prefix / sizeof *words;
    for (size_t i = 0; i < sizeof bindings / sizeof *bindings; ++i) {
        uint64_t va = bindings[i].va;
        if (!va)
            continue;
        /* VDPAU application 9 binds addresses in a single 256-byte-unit
         * word on both classes. The firmware parser uses two words. */
        if (!run->firmware_parser) {
            if (va >> 40)
                return -EOVERFLOW;
            words[count++] = PB_INC(SUBCH_NVDEC, bindings[i].method, 1);
            words[count++] = va >> 8;
        } else {
            const uint32_t address[] = { ADDRESS(bindings[i].method, va) };
            memcpy(words + count, address, sizeof address);
            count += sizeof address / sizeof *words;
        }
    }
#undef ADDRESS
#undef METHOD
    memcpy(words + count, execute, sizeof execute);
    return channel_submit_picture(channel, words, count + sizeof execute / sizeof *words, fence);
}

static int compare_picture(struct vp9_run *run, unsigned index)
{
    if (run->display)
        return dmabuf_display_compare(run->display, index, H_DEST + index, run->expected, run->result);
    unsigned bytes_per_sample = run->depth > GST_VP9_BIT_DEPTH_8 ? 2 : 1;
    return compare_tiled_420_4row_gob(run->expected, run->surfaces[index].ptr, bytes_per_sample, run->result);
}

static int decode_picture(struct vp9_run *run, const uint8_t *packet, uint32_t bytes)
{
    struct decode_result *result = run->result;
    GstVp9FrameHdr header = {0};
    result->step = "parse VP9 header";
    if (gst_vp9_parser_parse_frame_header(run->parser, &header, packet, bytes) != GST_VP9_PARSER_OK)
        return -EINVAL;
    unsigned profile = run->depth > GST_VP9_BIT_DEPTH_8 ? GST_VP9_PROFILE_2 : GST_VP9_PROFILE_0;
    if (header.profile != profile)
        return -ENOTSUP;
    if (header.show_existing_frame) {
        unsigned slot = header.frame_to_show;
        if (slot >= VP9_REFS || !run->slots[slot])
            return -EINVAL;
        result->step = "compare retained VP9 picture";
        unsigned index = run->slots[slot] - 1;
        ++result->vp9_existing;
        result->vp9_existing_hidden += run->hidden[index];
        result->vp9_tile_grid_displays += run->tile_grid[index];
        return compare_picture(run, index);
    }
    if (run->parser->bit_depth != run->depth || !run->parser->subsampling_x || !run->parser->subsampling_y ||
        header.width != TEST_WIDTH || header.height != TEST_HEIGHT || header.intra_only ||
        run->decoded == MAX_RECONSTRUCTIONS)
        return -ENOTSUP;

    bool key = header.frame_type == GST_VP9_KEY_FRAME;
    unsigned context = key || header.error_resilient_mode ? 0 : header.frame_context_idx;
    if (context >= VP9_CONTEXTS)
        return -EINVAL;
    if (key || header.error_resilient_mode) {
        if (!run->firmware_parser) {
            vp9_reset_probabilities(&run->contexts[0]);
            for (unsigned i = 1; i < VP9_CONTEXTS; ++i)
                run->contexts[i] = run->contexts[0];
        }
        memset(run->adapted, 0, sizeof run->adapted);
        memset(&run->segmentation, 0, sizeof run->segmentation);
        memset((uint8_t *)run->scratch.ptr + SEGMENT_MAP0, 0, 2 * SEGMENT_MAP_BYTES);
        memcpy(run->ref_deltas, (int8_t[]){1, 0, -1, -1}, sizeof run->ref_deltas);
        memset(run->mode_deltas, 0, sizeof run->mode_deltas);
    }

    if (header.loopfilter.mode_ref_delta_enabled && header.loopfilter.mode_ref_delta_update) {
        for (unsigned i = 0; i < 4; ++i)
            if (header.loopfilter.update_ref_deltas[i])
                run->ref_deltas[i] = header.loopfilter.ref_deltas[i];
        for (unsigned i = 0; i < 2; ++i)
            if (header.loopfilter.update_mode_deltas[i])
                run->mode_deltas[i] = header.loopfilter.mode_deltas[i];
    }

    unsigned index = run->decoded;
    uint64_t dest = run->va[index];
    uint64_t refs[3] = {dest, dest, dest};
    if (!key) {
        for (unsigned i = 0; i < 3; ++i) {
            unsigned slot = header.ref_frame_indices[i];
            if (slot >= VP9_REFS || !run->slots[slot])
                return -EINVAL;
            refs[i] = run->va[run->slots[slot] - 1];
        }
    }
    nvdec_vp9_pic_s desc;
    nvdec_vp9EntropyProbs_t *saved = &run->contexts[context];
    result->step = "prepare VP9 descriptor and probabilities";
    int rc = prepare_picture(run, &header, packet, bytes, saved, &desc);
    if (rc)
        return rc;
    result->step = "submit/wait VP9 picture";
    rc = submit_picture(run, dest, refs, index + 1);
    if (rc)
        return rc;
    const uint8_t *scratch = run->scratch.ptr;
    const nvdec_status_s *status = (const void *)(scratch + STATUS);
    result->step = "check VP9 firmware status";
    if (!status->mbs_correctly_decoded || status->mbs_in_error || status->error_status)
        return -EIO;

    /* Map reuse keeps the previous read binding, even when references refresh. */
    if (desc.segmentMapUpdate) {
        result->vp9_segment_temporal += desc.segmentMapTemporalUpdate && run->segmentation.map_written;
        ++result->vp9_segment_writes;
        run->segmentation.map_in_second_buffer = !run->segmentation.map_in_second_buffer;
        run->segmentation.map_written = true;
    } else if (desc.segmentEnabled && run->segmentation.map_written) {
        ++result->vp9_segment_reuses;
    }
    result->vp9_inter += !key;
    result->vp9_loaded_adapted += !key && run->adapted[context];
    if (!run->firmware_parser && header.refresh_frame_context) {
        const nvdec_vp9EntropyProbs_t *working = (const void *)(scratch + PROBS);
        if (header.frame_parallel_decoding_mode) {
            saved->a = working->a;
            run->adapted[context] = false;
        } else {
            /* Backward adaptation starts from the pre-header context. For
             * keyframes only coefficients adapt, so retain forward updates
             * to the other tables from the working context. */
            nvdec_vp9EntropyProbs_t prior = *saved;
            vp9_adapt_probabilities(saved, (const void *)(scratch + COUNTS), &desc);
            bool changed = memcmp(&prior, saved, sizeof prior) != 0;
            run->adapted[context] |= changed;
            result->vp9_adapted += changed;
            if (key)
                memcpy(&saved->a, &working->a, offsetof(nvdec_vp9AdaptiveEntropyProbs_t, probCoeffs));
        }
    }
    unsigned refresh = key ? 255 : header.refresh_frame_flags;
    for (unsigned i = 0; i < VP9_REFS; ++i)
        if (refresh & (1u << i))
            run->slots[i] = index + 1;
    run->previous_key = key;
    run->previous_show = header.show_frame;
    ++run->decoded;
    run->hidden[index] = !header.show_frame;
    run->tile_grid[index] = header.log2_tile_rows && header.log2_tile_columns;
    result->vp9_hidden += run->hidden[index];
    if (!header.show_frame)
        return 0;
    result->vp9_tile_grid_displays += run->tile_grid[index];
    result->step = "compare displayed VP9 picture";
    return compare_picture(run, index);
}

static int decode_ivf(struct vp9_run *run, FILE *input)
{
    uint8_t header[32], packet_header[12];
    if (fread(header, 1, sizeof header, input) != sizeof header ||
        memcmp(header, "DKIF\x00\x00\x20\x00VP90", 12))
        return -EINVAL;
    uint8_t *packet = malloc(STREAM_CAPACITY);
    if (!packet)
        return -ENOMEM;
    int rc = 0;
    size_t got;
    while ((got = fread(packet_header, 1, sizeof packet_header, input)) == sizeof packet_header) {
        uint32_t bytes = GST_READ_UINT32_LE(packet_header);
        if (!bytes || bytes > STREAM_CAPACITY || fread(packet, 1, bytes, input) != bytes) {
            rc = -EINVAL;
            break;
        }
        GstVp9SuperframeInfo group = {0};
        if (gst_vp9_parser_parse_superframe_info(run->parser, &group, packet, bytes) != GST_VP9_PARSER_OK) {
            rc = -EINVAL;
            break;
        }
        if (group.superframe_index_size > bytes) {
            rc = -EINVAL;
            break;
        }
        bytes -= group.superframe_index_size;
        if (!group.frames_in_superframe) {
            group.frame_sizes[0] = bytes;
            group.frames_in_superframe = 1;
        }
        run->result->vp9_superframes += group.frames_in_superframe > 1;
        size_t offset = 0;
        for (unsigned i = 0; i < group.frames_in_superframe; ++i) {
            unsigned length = group.frame_sizes[i];
            if (!length || length > bytes - offset) {
                rc = -EINVAL;
                break;
            }
            rc = decode_picture(run, packet + offset, length);
            if (rc)
                break;
            offset += length;
        }
        if (!rc && offset != bytes)
            rc = -EINVAL;
        if (rc)
            break;
    }
    if (!rc && (got || ferror(input) || !run->decoded))
        rc = -EINVAL;
    free(packet);
    return rc;
}

#define CHECK(expr, what) do { result->step = (what); rc = (expr); if (rc) goto done; } while (0)
int vp9_test(struct channel *channel, const char *dir, const char *sample, const char *reference,
             unsigned depth, bool display, enum vp9_native_mode native_mode, bool show_mismatch, struct decode_result *result)
{
    struct vp9_run run = { .channel = channel, .result = result, .depth = depth };
    run.native_mode = display ? native_mode : VP9_NATIVE_OFF;
    run.firmware_parser = run.native_mode != VP9_NATIVE_OFF && run.native_mode != VP9_NATIVE_HOST;
    if (run.firmware_parser && !channel->video.vp9_firmware_parser)
        return -ENOTSUP;
    switch (depth) {
    case GST_VP9_BIT_DEPTH_8:
        run.surface_selector = NV12_SURFACE_SELECTOR;
        break;
    case GST_VP9_BIT_DEPTH_10:
        run.surface_selector = P010_SURFACE_SELECTOR;
        break;
    case GST_VP9_BIT_DEPTH_12:
        run.surface_selector = P012_SURFACE_SELECTOR;
        break;
    default:
        return -ENOTSUP;
    }
    if (!channel->video.extended_setup)
        run.surface_selector = 0;
    run.surface_bytes = TEST_SURFACE_BYTES * (depth > GST_VP9_BIT_DEPTH_8 ? 2 : 1);
    if (display)
        run.surface_bytes = (run.surface_bytes + 0xffffu) & ~0xffffu;
    int rc = 0;
    FILE *input = fixture_open(dir, sample);
    CHECK(input ? 0 : -errno, "open fixture");
    run.expected = fixture_open(dir, reference);
    CHECK(run.expected ? 0 : -errno, "open fixture");
    run.parser = gst_vp9_parser_new();
    CHECK(run.parser ? 0 : -ENOMEM, "create VP9 parser");
    CHECK(channel_sysmem(channel, H_SCRATCH, SCRATCH_BYTES, &run.scratch), "allocate VP9 scratch");
    memset(run.scratch.ptr, 0, SCRATCH_BYTES);
    if (run.firmware_parser)
        vp9_reset_probabilities((void *)((uint8_t *)run.scratch.ptr + PARSER_DEFAULTS));
    CHECK(channel_map(channel, H_SCRATCH, SCRATCH_BYTES, DMA_4KB | DMA_COHERENT, &run.scratch_va), "map VP9 scratch");
    if (display)
        CHECK(dmabuf_display_open(&run.display, channel, TEST_WIDTH, TEST_HEIGHT,
                                  TEST_UV_OFFSET * (depth > 8 ? 2 : 1), depth, MAX_RECONSTRUCTIONS, run.surface_bytes,
                                  &result->display_native_modifier, native_mode != VP9_NATIVE_OFF, show_mismatch), "open VP9 DMA-BUF renderer");
    for (unsigned i = 0; i < MAX_RECONSTRUCTIONS; ++i) {
        if (display) {
            CHECK(dmabuf_alloc_vram(channel->rm, H_DEST + i, run.surface_bytes), "allocate exportable VP9 VRAM");
            CHECK(channel_map(channel, H_DEST + i, run.surface_bytes, DMA_DEFER_TLB | DMA_4KB,
                              &run.va[i]), "map exportable VP9 VRAM into NVDEC");
        } else {
            CHECK(channel_surface(channel, H_DEST + i, run.surface_bytes, &run.surfaces[i], &run.va[i]),
                  "allocate VP9 reconstruction");
        }
    }
    CHECK(channel_invalidate(channel), "invalidate VP9 GPU TLB");
    CHECK(decode_ivf(&run, input), "read VP9 IVF");
    CHECK(fgetc(run.expected) != EOF || ferror(run.expected) ? -EIO : 0, "check VP9 reference frame count");
done:
    dmabuf_display_close(run.display);
    if (input)
        fclose(input);
    if (run.expected)
        fclose(run.expected);
    if (run.parser)
        gst_vp9_parser_free(run.parser);
    for (unsigned i = 0; i < MAX_RECONSTRUCTIONS; ++i)
        if (run.surfaces[i].base)
            munmap(run.surfaces[i].base, run.surfaces[i].maplen);
    if (run.scratch.base)
        munmap(run.scratch.base, run.scratch.maplen);
    return rc;
}
