#include "codec.h"
#include "dmabuf.h"
#include "dmabuf_display.h"
#include "kepler_video.h"
#include <classes/video/nvdec_drv.h>

#define GST_USE_UNSTABLE_API
#include <gst/codecparsers/gstvc1parser.h>

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

enum {
    WIDTH = 320, HEIGHT = 240, PADDED_Y_ROWS = 256, PADDED_UV_ROWS = 128,
    UV_OFFSET = WIDTH * PADDED_Y_ROWS, SURFACE_BYTES = 0x20000, SURFACES = 2,
    H_SCRATCH = 0x70, H_SURFACE,
    SETUP = 0, SLICES = 0x200, STATUS = 0x400, PIC_SCRATCH = 0x600,
    HISTORY = 0x800, COLOC = 0x4400, STREAM = 0x10000, SCRATCH_BYTES = 0x110000,
    ADDRESS_UNIT = 256, START_CODE_BYTES = 4, STREAM_PADDING = 16,
    VC1_ADVANCED_PROFILE = 2, PICTURE_SCRATCH_BYTES = 0x200,
};

struct vc1_run {
    struct channel *channel;
    struct decode_result *result;
    struct dmabuf_display *display;
    struct kepler_video kepler;
    FILE *expected;
    rm_mapping scratch;
    uint64_t scratch_va, surface_va[SURFACES];
    GstVC1SeqHdr seq;
    bool have_sequence, have_entry, have_reference;
    unsigned last_slot, submissions;
};

_Static_assert(sizeof(nvdec_vc1_pic_s) <= SLICES, "VC-1 setup overlaps slice offsets");
_Static_assert(UV_OFFSET + WIDTH * PADDED_UV_ROWS <= SURFACE_BYTES, "VC-1 surface size");

static int submit_picture(struct vc1_run *run, unsigned slot, unsigned ref)
{
    uint64_t scratch = run->scratch_va;
    uint64_t dest_va = run->surface_va[slot], ref_va = run->surface_va[ref];
    unsigned fence = ++run->submissions;
    enum {
        CONTROL = DRF_DEF(C9B0, _SET_CONTROL_PARAMS, _CODEC_TYPE, _VC1) |
                  DRF_NUM(C9B0, _SET_CONTROL_PARAMS, _GPTIMER_ON, 1) |
                  DRF_NUM(C9B0, _SET_CONTROL_PARAMS, _ERROR_FRM_IDX, 1) |
                  DRF_NUM(C9B0, _SET_CONTROL_PARAMS, _MBTIMER_ON, 1) |
                  DRF_NUM(C9B0, _SET_CONTROL_PARAMS, _EVENT_TRACE_LOGGING_ON, 1),
    };
    if (((scratch + SCRATCH_BYTES - 1) | dest_va | ref_va) >> 40)
        return -EOVERFLOW;
#define WORD(method, value) PB_INC(SUBCH_NVDEC, NVC9B0_##method, 1), (value)
#define ADDR(method, offset) WORD(method, (scratch + (offset)) / ADDRESS_UNIT)
    const uint32_t words[] = {
        WORD(SET_APPLICATION_ID, NVC9B0_SET_APPLICATION_ID_ID_VC1),
        WORD(SET_WATCHDOG_TIMER, 0x0fffffff),
        WORD(SET_CONTROL_PARAMS, CONTROL),
        ADDR(SET_DRV_PIC_SETUP_OFFSET, SETUP),
        ADDR(SET_IN_BUF_BASE_OFFSET, STREAM),
        WORD(SET_PICTURE_INDEX, fence),
        ADDR(SET_SLICE_OFFSETS_BUF_OFFSET, SLICES),
        ADDR(SET_PIC_SCRATCH_BUF_OFFSET, PIC_SCRATCH),
        ADDR(SET_HISTORY_OFFSET, HISTORY),
        ADDR(SET_COLOC_DATA_OFFSET, COLOC),
        ADDR(SET_NVDEC_STATUS_OFFSET, STATUS),
        WORD(SET_PICTURE_LUMA_OFFSET0, dest_va / ADDRESS_UNIT),
        WORD(SET_PICTURE_LUMA_OFFSET1, ref_va / ADDRESS_UNIT),
        WORD(SET_PICTURE_LUMA_OFFSET2, dest_va / ADDRESS_UNIT),
        WORD(SET_PICTURE_CHROMA_OFFSET0, dest_va / ADDRESS_UNIT),
        WORD(SET_PICTURE_CHROMA_OFFSET1, ref_va / ADDRESS_UNIT),
        WORD(SET_PICTURE_CHROMA_OFFSET2, dest_va / ADDRESS_UNIT),
        WORD(SET_DISPLAY_BUF_LUMA_OFFSET, dest_va / ADDRESS_UNIT),
        WORD(SET_DISPLAY_BUF_CHROMA_OFFSET, dest_va / ADDRESS_UNIT),
        WORD(EXECUTE, DRF_DEF(C9B0, _EXECUTE, _NOTIFY, _DISABLE)),
    };
#undef ADDR
#undef WORD
    _Static_assert(sizeof words <= PB_PICTURE_BYTES, "VC-1 command slot");
    return channel_submit_picture(run->channel, words, sizeof words / sizeof *words, fence);
}

/* GStreamer reads the RBSP. NVDEC receives the original bytestream with its start code. */
static size_t unescape(uint8_t *out, const uint8_t *data, size_t size)
{
    unsigned zeros = 0;
    size_t written = 0;
    for (size_t i = 0; i < size; ++i) {
        uint8_t byte = data[i];
        if (zeros >= 2 && byte == 3 && i + 1 < size && data[i + 1] <= 3) {
            zeros = 0;
            continue;
        }
        out[written++] = byte;
        zeros = byte ? 0 : zeros + 1;
    }
    return written;
}

static int decode_picture(struct vc1_run *run, const uint8_t *data, size_t size, const GstVC1FrameHdr *frame)
{
    const GstVC1AdvancedSeqHdr *seq = &run->seq.advanced;
    const GstVC1EntryPointHdr *entry = &seq->entrypoint;
    bool intra = frame->ptype == GST_VC1_PICTURE_TYPE_I;
    bool skipped = frame->ptype == GST_VC1_PICTURE_TYPE_SKIPPED;
    if (frame->pic.advanced.fcm != GST_VC1_FRAME_PROGRESSIVE ||
        (!intra && (!run->have_reference || (!skipped && frame->ptype != GST_VC1_PICTURE_TYPE_P))))
        return -ENOTSUP;
    unsigned slot = run->have_reference ? run->last_slot ^ 1 : 0;
    bool split = run->kepler.memory.ptr != NULL;
    size_t limit = split ? K_STREAM_BYTES : SCRATCH_BYTES - STREAM;
    if (size > limit - STREAM_PADDING)
        return -EOVERFLOW;

    uint8_t *scratch = run->scratch.ptr;
    nvdec_vc1_pic_s desc = {
        .explicitEOSPresentFlag = 1,
        .stream_len = size + STREAM_PADDING,
        .slice_count = 1,
        .scratch_pic_buffer_size = PICTURE_SCRATCH_BYTES,
        .FrameWidth = WIDTH, .FrameHeight = HEIGHT,
        .profile = VC1_ADVANCED_PROFILE,
        .postprocflag = seq->postprocflag,
        .pulldown = seq->pulldown,
        .interlace = seq->interlace,
        .tfcntrflag = seq->tfcntrflag,
        .finterpflag = seq->finterpflag,
        .psf = seq->psf,
        .tileFormat = 1, /* KBL */
        .maxbframes = 7, /* Advanced-profile value in both C2B0 and CFB0 captures. */
        .dquant = entry->dquant,
        .panscan_flag = entry->panscan_flag,
        .refdist_flag = entry->refdist_flag,
        .quantizer = entry->quantizer,
        .extended_mv = entry->extended_mv,
        .extended_dmv = entry->extended_dmv,
        .overlap = entry->overlap,
        .vstransform = entry->vstransform,
        .HistBufferSize = (COLOC - HISTORY) / ADDRESS_UNIT,
        .FrameStride = {WIDTH, WIDTH},
        .luma_bot_offset = WIDTH * PADDED_Y_ROWS / 2 / ADDRESS_UNIT,
        .chroma_top_offset = UV_OFFSET / ADDRESS_UNIT,
        .chroma_bot_offset = (UV_OFFSET + WIDTH * PADDED_UV_ROWS / 2) / ADDRESS_UNIT,
        .chroma_frame_offset = UV_OFFSET / ADDRESS_UNIT,
        .CodedWidth = WIDTH, .CodedHeight = HEIGHT,
        .loopfilter = entry->loopfilter,
        .fastuvmc = entry->fastuvmc,
        .output_memory_layout = 0, /* Progressive NV12. */
    };
    if (split) {
        /* The R470 trace binds both reference slots to the previous picture,
         * including the latest reference rather than the destination. */
        int rc = vc1_kepler_submit(&run->kepler, run->channel, ++run->submissions, &desc,
                                   data, size, run->surface_va[slot],
                                   run->surface_va[intra ? slot : run->last_slot]);
        if (rc) {
            run->result->step = run->kepler.step;
            return rc;
        }
    } else {
        *(nvdec_vc1_pic_s *)(scratch + SETUP) = desc;
        /* Firmware parses the picture syntax from the start-coded payload. */
        *(uint32_t *)(scratch + SLICES) = 0;
        memcpy(scratch + STREAM, data, size);
        memset(scratch + STREAM + size, 0, STREAM_PADDING);
        memset(scratch + STATUS, 0, sizeof(nvdec_status_s));
        run->result->step = "submit/wait VC-1 picture";
        int rc = submit_picture(run, slot, intra ? slot : run->last_slot);
        if (rc)
            return rc;
        const nvdec_status_s *status = (const void *)(scratch + STATUS);
        run->result->step = "check VC-1 firmware status";
        if (status->mbs_in_error || status->error_status || status->slice_header_error_code ||
            (!skipped && status->mbs_correctly_decoded != (WIDTH / 16) * (HEIGHT / 16)))
            return -EIO;
    }
    run->have_reference = true;
    run->last_slot = slot;
    ++run->result->types[skipped ? 0 : intra ? 1 : 2];
    if (split) {
        run->result->step = "compare VC-1 NV12";
        return kepler_video_compare_format(&run->kepler, slot, WIDTH, HEIGHT, UV_OFFSET,
                                           run->expected, run->result);
    }
    return dmabuf_display_compare(run->display, slot, H_SURFACE + slot, run->expected, run->result);
}

static int decode_stream(struct vc1_run *run, const uint8_t *bytes, size_t size)
{
    uint8_t *rbsp = malloc(size);
    if (!rbsp)
        return -ENOMEM;
    int rc = 0;
    for (size_t offset = 0; offset + START_CODE_BYTES <= size;) {
        run->result->step = "parse VC-1 BDU";
        GstVC1BDU bdu = {0};
        size_t remaining = size - offset;
        GstVC1ParserResult parsed = gst_vc1_identify_next_bdu(bytes + offset, remaining, &bdu);
        if (parsed == GST_VC1_PARSER_NO_BDU_END && bdu.offset < remaining)
            bdu.size = remaining - bdu.offset;
        else if (parsed != GST_VC1_PARSER_OK) {
            rc = -EINVAL;
            break;
        }
        if (bdu.offset < START_CODE_BYTES || bdu.offset > remaining || bdu.size > remaining - bdu.offset) {
            rc = -EINVAL;
            break;
        }
        const uint8_t *body = bytes + offset + bdu.offset;
        size_t length = unescape(rbsp, body, bdu.size);
        if (bdu.type == GST_VC1_SEQUENCE) {
            if (gst_vc1_parse_sequence_header(rbsp, length, &run->seq) != GST_VC1_PARSER_OK)
                rc = -EINVAL;
            else if (run->seq.profile != GST_VC1_PROFILE_ADVANCED || run->seq.advanced.interlace ||
                     run->seq.advanced.psf || run->seq.advanced.colordiff_format != 1)
                rc = -ENOTSUP;
            run->have_sequence = !rc;
            run->have_entry = run->have_reference = false;
        } else if (bdu.type == GST_VC1_ENTRYPOINT) {
            GstVC1EntryPointHdr entry = {0};
            if (!run->have_sequence ||
                gst_vc1_parse_entry_point_header(rbsp, length, &entry, &run->seq) != GST_VC1_PARSER_OK)
                rc = -EINVAL;
            else if ((entry.coded_size_flag ? entry.coded_width : run->seq.advanced.max_coded_width) != WIDTH ||
                     (entry.coded_size_flag ? entry.coded_height : run->seq.advanced.max_coded_height) != HEIGHT ||
                     entry.range_mapy_flag || entry.range_mapuv_flag)
                rc = -ENOTSUP;
            run->seq.advanced.entrypoint = entry;
            run->have_entry = !rc;
        } else if (bdu.type == GST_VC1_FRAME) {
            GstVC1FrameHdr frame = {0};
            if (!run->have_entry ||
                gst_vc1_parse_frame_header(rbsp, length, &frame, &run->seq, NULL) != GST_VC1_PARSER_OK)
                rc = -EINVAL;
            else
                rc = decode_picture(run, body - START_CODE_BYTES, bdu.size + START_CODE_BYTES, &frame);
        } else if (bdu.type == GST_VC1_SLICE || bdu.type == GST_VC1_FIELD) {
            rc = -ENOTSUP;
        }
        if (rc)
            break;
        offset += bdu.offset + bdu.size;
    }
    free(rbsp);
    return rc;
}

#define CHECK(expr, label) do { result->step = (label); rc = (expr); if (rc) goto done; } while (0)

int vc1_test(struct channel *channel, const char *dir, const char *sample, const char *reference,
             struct decode_result *result)
{
    struct vc1_run run = {.channel = channel, .result = result};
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
    result->step = "read VC-1 fixture";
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
                                 WIDTH, HEIGHT, UV_OFFSET);
        if (rc) {
            result->step = run.kepler.step;
            goto done;
        }
    } else {
        CHECK(channel_sysmem(channel, H_SCRATCH, SCRATCH_BYTES, &run.scratch), "allocate VC-1 scratch");
        memset(run.scratch.ptr, 0, SCRATCH_BYTES);
        CHECK(channel_map(channel, H_SCRATCH, SCRATCH_BYTES, DMA_4KB | DMA_COHERENT, &run.scratch_va),
              "map VC-1 scratch");
        for (unsigned i = 0; i < SURFACES; ++i) {
            CHECK(dmabuf_alloc_vram(channel->rm, H_SURFACE + i, SURFACE_BYTES), "allocate VC-1 VRAM");
            CHECK(channel_map(channel, H_SURFACE + i, SURFACE_BYTES, DMA_DEFER_TLB | DMA_4KB, &run.surface_va[i]),
                  "map VC-1 VRAM");
        }
        CHECK(channel_invalidate(channel), "invalidate VC-1 GPU TLB");
        CHECK(dmabuf_display_open(&run.display, channel, WIDTH, HEIGHT, UV_OFFSET, 8, SURFACES, SURFACE_BYTES,
                                  &result->display_native_modifier, true, false), "open VC-1 EGL renderer");
    }
    rc = decode_stream(&run, data, size);
    if (rc)
        goto done;
    CHECK(!result->types[1] || !result->types[2] || !result->types[0] ? -EINVAL : 0,
          "check VC-1 I/P/skipped coverage");
    CHECK(result->frames != run.submissions || fgetc(run.expected) != EOF || ferror(run.expected)
          ? -EIO : 0, "check VC-1 reference frame count");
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
