#include "codec.h"
#include "dmabuf.h"
#include "dmabuf_display.h"
#include "kepler_video.h"
#include <classes/video/nvdec_drv.h>

#define GST_USE_UNSTABLE_API
#include <gst/codecparsers/gstmpeg4parser.h>

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

enum {
    H_SCRATCH = 0x70, H_SURFACE, SURFACES = 3,
    SETUP = 0, STATUS = 0x200, PIC_SCRATCH = 0x400,
    PIC_SCRATCH_BYTES = 0x400, HISTORY = PIC_SCRATCH + PIC_SCRATCH_BYTES,
    HISTORY_BYTES = 0x7800, COLOC = HISTORY + HISTORY_BYTES, COLOC_BYTES = 0x2d400,
    STREAM = 0x40000, STREAM_BYTES = 0x100000, SCRATCH_BYTES = STREAM + STREAM_BYTES,
    SURFACE_BYTES = 0x60000, ADDRESS_UNIT = 256, START_CODE_BYTES = 4, STREAM_PADDING = 16,
    WATCHDOG_CYCLES = 0x0effffff,
    B_VOP_END_STATUS = 8,
};

struct mpeg4_run {
    struct channel *channel;
    struct decode_result *result;
    struct dmabuf_display *display;
    struct kepler_video kepler;
    FILE *expected;
    rm_mapping scratch;
    uint64_t scratch_va, surface_va[SURFACES];
    GstMpeg4VideoObjectLayer vol;
    bool have_vol;
    unsigned latest, older, submitted;
    bool have_older;
    int64_t time_base, previous_base, latest_time, older_time;
};

_Static_assert(sizeof(nvdec_mpeg4_pic_s) <= STATUS, "MPEG-4 descriptor overlaps status");
_Static_assert(STATUS + sizeof(nvdec_status_s) <= PIC_SCRATCH, "MPEG-4 status overlaps scratch");
_Static_assert(COLOC + COLOC_BYTES <= STREAM, "MPEG-4 colocated data overlaps bitstream");

static int submit_picture(struct mpeg4_run *run, unsigned slot, unsigned forward_slot, unsigned backward_slot)
{
    uint64_t scratch = run->scratch_va, dest = run->surface_va[slot];
    uint64_t forward = run->surface_va[forward_slot], backward = run->surface_va[backward_slot];
    unsigned fence = run->submitted + 1;
    enum {
        CONTROL = DRF_DEF(C9B0, _SET_CONTROL_PARAMS, _CODEC_TYPE, _MPEG4) |
                  DRF_NUM(C9B0, _SET_CONTROL_PARAMS, _ERR_CONCEAL_ON, 1) |
                  DRF_NUM(C9B0, _SET_CONTROL_PARAMS, _MBTIMER_ON, 1),
    };
    if (((scratch + SCRATCH_BYTES - 1) | dest | forward | backward) >> 40)
        return -EOVERFLOW;
#define WORD(method, value) PB_INC(SUBCH_NVDEC, NVC9B0_##method, 1), (uint32_t)(value)
#define ADDRESS(method, va) WORD(method, (va) / ADDRESS_UNIT)
    const uint32_t words[] = {
        WORD(SET_APPLICATION_ID, NVC9B0_SET_APPLICATION_ID_ID_MPEG4),
        WORD(SET_WATCHDOG_TIMER, WATCHDOG_CYCLES),
        WORD(SET_CONTROL_PARAMS, CONTROL),
        ADDRESS(SET_DRV_PIC_SETUP_OFFSET, scratch + SETUP),
        ADDRESS(SET_IN_BUF_BASE_OFFSET, scratch + STREAM),
        WORD(SET_PICTURE_INDEX, fence),
        ADDRESS(SET_PIC_SCRATCH_BUF_OFFSET, scratch + PIC_SCRATCH),
        ADDRESS(SET_HISTORY_OFFSET, scratch + HISTORY),
        ADDRESS(SET_COLOC_DATA_OFFSET, scratch + COLOC),
        ADDRESS(SET_NVDEC_STATUS_OFFSET, scratch + STATUS),
        ADDRESS(SET_PICTURE_LUMA_OFFSET0, dest),
        ADDRESS(SET_PICTURE_LUMA_OFFSET1, forward),
        ADDRESS(SET_PICTURE_LUMA_OFFSET2, backward),
        ADDRESS(SET_PICTURE_CHROMA_OFFSET0, dest),
        ADDRESS(SET_PICTURE_CHROMA_OFFSET1, forward),
        ADDRESS(SET_PICTURE_CHROMA_OFFSET2, backward),
        WORD(EXECUTE, DRF_DEF(C9B0, _EXECUTE, _NOTIFY, _DISABLE)),
    };
#undef ADDRESS
#undef WORD
    _Static_assert(sizeof words <= PB_PICTURE_BYTES, "MPEG-4 command slot");
    return channel_submit_picture(run->channel, words, sizeof words / sizeof *words, fence);
}

static int compare_picture(struct mpeg4_run *run, unsigned slot, struct decode_result *result)
{
    if (run->kepler.memory.ptr)
        return kepler_video_compare(&run->kepler, slot, run->expected, result);
    return dmabuf_display_compare(run->display, slot, H_SURFACE + slot, run->expected, result);
}

static int decode_picture(struct mpeg4_run *run, const uint8_t *data, size_t size,
                          const GstMpeg4VideoObjectPlane *vop)
{
    bool intra = vop->coding_type == GST_MPEG4_I_VOP;
    bool bidirectional = vop->coding_type == GST_MPEG4_B_VOP;
    bool split = run->kepler.memory.ptr != NULL;
    if (!vop->coded || (!intra && !run->submitted) ||
        (!intra && !bidirectional && vop->coding_type != GST_MPEG4_P_VOP) ||
        (bidirectional && !run->have_older))
        return -ENOTSUP;
    if (vop->time_increment >= run->vol.vop_time_increment_resolution)
        return -EINVAL;
    if (size > (split ? K_STREAM_BYTES : STREAM_BYTES) - STREAM_PADDING)
        return -EOVERFLOW;

    int64_t base = bidirectional ? run->previous_base : run->time_base;
    base += vop->modulo_time_base;
    int64_t time = base * run->vol.vop_time_increment_resolution + vop->time_increment;
    int64_t trd = bidirectional ? run->latest_time - run->older_time :
                  run->submitted ? time - run->latest_time : 0;
    int64_t trb = bidirectional ? time - run->older_time : 0;
    if (trd < 0 || trd > INT16_MAX || (bidirectional && (trb <= 0 || trb >= trd)))
        return -EINVAL;

    unsigned slot = 0;
    while (run->submitted && (slot == run->latest || (bidirectional && slot == run->older)))
        ++slot;
    unsigned forward = bidirectional ? run->older : intra ? slot : run->latest;
    unsigned backward = bidirectional ? run->latest : slot;
    uint8_t *scratch = run->scratch.ptr;
    nvdec_mpeg4_pic_s desc = {
        .stream_len = size + STREAM_PADDING,
        .slice_count = 1,
        .scratch_pic_buffer_size = PIC_SCRATCH_BYTES,
        .FrameWidth = run->vol.width,
        .FrameHeight = run->vol.height,
        .vop_time_increment_bitcount = run->vol.vop_time_increment_bits,
        .resync_marker_disable = run->vol.resync_marker_disable,
        .tileFormat = 1, /* KBL */
        .width = run->vol.width,
        .height = run->vol.height,
        .FrameStride = {TEST_WIDTH, TEST_WIDTH},
        .luma_bot_offset = TEST_UV_OFFSET / 2 / ADDRESS_UNIT,
        .chroma_top_offset = TEST_UV_OFFSET / ADDRESS_UNIT,
        .chroma_bot_offset = (TEST_UV_OFFSET + TEST_UV_OFFSET / 4) / ADDRESS_UNIT,
        .chroma_frame_offset = TEST_UV_OFFSET / ADDRESS_UNIT,
        .HistBufferSize = HISTORY_BYTES / ADDRESS_UNIT,
        .trd = {trd, bidirectional ? trd : 0},
        .trb = {trb, trb},
        .vop_fcode_forward = intra ? 1 : vop->fcode_forward,
        .vop_fcode_backward = bidirectional ? vop->fcode_backward : 1,
        .curr_output_memory_layout = 0,
        /* VDPAU submits both reference picture types with ptype 0 on C2B0 and CFB0. */
        .ptype = split ? vop->coding_type :
                 bidirectional ? GST_MPEG4_B_VOP : GST_MPEG4_I_VOP,
        .rnd = vop->rounding_type,
        .ref_memory_layout = {0, 0},
    };
    int rc;
    if (split) {
        rc = mpeg4_kepler_submit(&run->kepler, run->channel, run->submitted + 1, &desc,
                                 data, size, run->surface_va[slot], run->surface_va[forward],
                                 run->surface_va[backward]);
        if (rc) {
            run->result->step = run->kepler.step;
            return rc;
        }
    } else {
        *(nvdec_mpeg4_pic_s *)(scratch + SETUP) = desc;
        memcpy(scratch + STREAM, data, size);
        memset(scratch + STREAM + size, 0, STREAM_PADDING);
        memset(scratch + STATUS, 0, sizeof(nvdec_status_s));
        run->result->step = "submit/wait MPEG-4 picture";
        rc = submit_picture(run, slot, forward, backward);
        if (rc)
            return rc;
        const nvdec_status_s *status = (const void *)(scratch + STATUS);
        run->result->step = "check MPEG-4 firmware status";
        /* CFB0 can report status 8 after a complete B-VOP matching VDPAU. */
        bool status_ok = !status->error_status ||
                         (bidirectional && status->error_status == B_VOP_END_STATUS);
        if (!status_ok || status->mbs_in_error || status->slice_header_error_code ||
            status->mbs_correctly_decoded != (TEST_WIDTH / 16) * ((TEST_HEIGHT + 15) / 16))
            return -EIO;
    }
    ++run->result->types[vop->coding_type + 1];
    if (bidirectional) {
        ++run->submitted;
        return compare_picture(run, slot, run->result);
    }

    /* The latest reference stays pending until the next reference is decoded. */
    if (run->submitted) {
        rc = compare_picture(run, run->latest, run->result);
        if (rc)
            return rc;
        run->have_older = true;
        run->older = run->latest;
        run->older_time = run->latest_time;
    }
    run->latest = slot;
    run->latest_time = time;
    run->previous_base = run->time_base;
    run->time_base = base;
    ++run->submitted;
    return 0;
}

static size_t start_code(const uint8_t *data, size_t size, size_t from)
{
    for (size_t i = from; i + START_CODE_BYTES <= size; ++i)
        if (data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 1)
            return i;
    return size;
}

static int decode_stream(struct mpeg4_run *run, const uint8_t *data, size_t size)
{
    size_t packet_start = start_code(data, size, 0);
    if (packet_start != 0)
        return -EINVAL;
    for (size_t pos = packet_start; pos < size;) {
        unsigned code = data[pos + START_CODE_BYTES - 1];
        size_t next = start_code(data, size, pos + START_CODE_BYTES);
        size_t unit_size = next - pos;
        if (code >= GST_MPEG4_VIDEO_LAYER_FIRST && code <= GST_MPEG4_VIDEO_LAYER_LAST) {
            run->result->step = "parse MPEG-4 video object layer";
            GstMpeg4VideoObjectLayer vol = {0};
            if (gst_mpeg4_parse_video_object_layer(&vol, NULL, data + pos + 3, unit_size - 3) != GST_MPEG4_PARSER_OK)
                return -EINVAL;
            if (vol.width != TEST_WIDTH || vol.height != TEST_HEIGHT || vol.interlaced ||
                (vol.control_parameters && vol.chroma_format != GST_MPEG4_CHROMA_4_2_0) ||
                vol.shape != GST_MPEG4_RECTANGULAR || vol.not_8_bit || vol.quant_type ||
                vol.quarter_sample || vol.sprite_enable || vol.data_partitioned || vol.scalability ||
                vol.newpred_enable || vol.reduced_resolution_vop_enable)
                return -ENOTSUP;
            if (run->have_vol && vol.vop_time_increment_resolution != run->vol.vop_time_increment_resolution)
                return -ENOTSUP;
            run->vol = vol;
            run->have_vol = true;
        } else if (code == GST_MPEG4_VIDEO_OBJ_PLANE) {
            run->result->step = "parse MPEG-4 video object plane";
            GstMpeg4VideoObjectPlane vop = {0};
            if (!run->have_vol ||
                gst_mpeg4_parse_video_object_plane(&vop, NULL, &run->vol, data + pos + 3,
                                                   unit_size - 3) != GST_MPEG4_PARSER_OK)
                return -EINVAL;
            int rc = decode_picture(run, data + packet_start, next - packet_start, &vop);
            if (rc)
                return rc;
            packet_start = next;
        }
        pos = next;
    }
    return 0;
}
#define CHECK(expr, label) do { result->step = (label); rc = (expr); if (rc) goto done; } while (0)

int mpeg4_test(struct channel *channel, const char *dir, const char *sample, const char *reference,
             bool expect_b, struct decode_result *result)
{
    struct mpeg4_run run = {.channel = channel, .result = result};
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
    result->step = "read MPEG-4 fixture";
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
        CHECK(channel_sysmem(channel, H_SCRATCH, SCRATCH_BYTES, &run.scratch), "allocate MPEG-4 scratch");
        memset(run.scratch.ptr, 0, SCRATCH_BYTES);
        CHECK(channel_map(channel, H_SCRATCH, SCRATCH_BYTES, DMA_4KB | DMA_COHERENT, &run.scratch_va),
              "map MPEG-4 scratch");
        for (unsigned i = 0; i < SURFACES; ++i) {
            CHECK(dmabuf_alloc_vram(channel->rm, H_SURFACE + i, SURFACE_BYTES), "allocate MPEG-4 VRAM");
            CHECK(channel_map(channel, H_SURFACE + i, SURFACE_BYTES, DMA_DEFER_TLB | DMA_4KB, &run.surface_va[i]),
                  "map MPEG-4 VRAM");
        }
        CHECK(channel_invalidate(channel), "invalidate MPEG-4 GPU TLB");
        CHECK(dmabuf_display_open(&run.display, channel, TEST_WIDTH, TEST_HEIGHT, TEST_UV_OFFSET, 8, SURFACES, SURFACE_BYTES,
                                  &result->display_native_modifier, true, false), "open MPEG-4 EGL renderer");
    }
    rc = decode_stream(&run, data, size);
    if (rc)
        goto done;
    CHECK(!result->types[1] || !result->types[2] || expect_b != (result->types[3] != 0)
              ? -EINVAL : 0, "check MPEG-4 picture coverage");
    CHECK(compare_picture(&run, run.latest, result), "compare final MPEG-4 reference");
    CHECK(result->frames != run.submitted || fgetc(run.expected) != EOF || ferror(run.expected)
          ? -EIO : 0, "check MPEG-4 reference frame count");
done:
    dmabuf_display_close(run.display);
    kepler_video_close(&run.kepler);
    if (run.scratch.base)
        munmap(run.scratch.base, run.scratch.maplen);
    if (run.expected)
        fclose(run.expected);
    fclose(input);
    free(data);
    return rc;
}
