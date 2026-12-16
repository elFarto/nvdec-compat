#include "codec.h"
#include "dmabuf.h"
#include "dmabuf_display.h"
#include <classes/video/nvdec_drv.h>

#define GST_USE_UNSTABLE_API
#include <gst/codecparsers/gstvp8parser.h>

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

enum {
    H_SCRATCH = 0x70, H_CONTEXT, H_SURFACE,
    REFERENCES = VP8_CURR_FRAME_SFC, SURFACES = REFERENCES + 1,
    SURFACE_BYTES = 0x60000, SETUP = 0, STATUS = 0x100,
    PROBS = 0, HISTORY = 0x4b00, CONTEXT_BYTES = 0x10000, STREAM = 0x1000,
    STREAM_BYTES = 0x100000, SCRATCH_BYTES = STREAM + STREAM_BYTES,
    ADDRESS_UNIT = 256, STRIDE_UNIT = 16, LUMA_ROWS = 384, CHROMA_ROWS = 192,
    CODED_HEIGHT = (TEST_HEIGHT + 15) & ~15,
    HISTORY_UNITS = 0x50, GPTIMER_CYCLES = 0x04d3f640, WATCHDOG_CYCLES = 0x186a00,
};

struct vp8_run {
    struct channel *channel;
    struct decode_result *result;
    struct dmabuf_display *display;
    FILE *expected;
    GstVp8Parser parser;
    rm_mapping scratch;
    uint64_t scratch_va, context_va, surface_va[SURFACES];
    unsigned reference[REFERENCES], submitted;
};

_Static_assert(sizeof(nvdec_vp8_pic_s) <= STATUS, "VP8 descriptor overlaps status");
_Static_assert(HISTORY + HISTORY_UNITS * ADDRESS_UNIT <= CONTEXT_BYTES, "VP8 history exceeds context");
_Static_assert(TEST_UV_OFFSET + TEST_WIDTH * CHROMA_ROWS <= SURFACE_BYTES, "VP8 surface size");

/* CFB0 places coefficient, mode and motion-vector probabilities in padded records. */
struct vp8_probabilities {
    uint8_t coefficients[4][8][3][12];
    uint8_t y_mode[4], uv_mode[4];
    uint8_t motion[2][20];
};

_Static_assert(sizeof(struct vp8_probabilities) == 0x4b0, "VP8 probability table size");

static int initialize_context(struct vp8_run *run)
{
    const struct rm_device *rm = run->channel->rm;
    rm_mapping map = {0};
    int rc = rm_map_cpu(rm, rm->subdevice, H_CONTEXT, CONTEXT_BYTES, &map);
    if (rc)
        return rc;
    memset(map.ptr, 0, CONTEXT_BYTES);
    struct vp8_probabilities *table = map.ptr;
    const GstVp8Parser *parser = &run->parser;
    for (unsigned type = 0; type < 4; ++type)
        for (unsigned band = 0; band < 8; ++band)
            for (unsigned ctx = 0; ctx < 3; ++ctx)
                memcpy(table->coefficients[type][band][ctx], parser->token_probs.prob[type][band][ctx],
                       sizeof parser->token_probs.prob[type][band][ctx]);
    memcpy(table->y_mode, parser->mode_probs.y_prob, sizeof parser->mode_probs.y_prob);
    memcpy(table->uv_mode, parser->mode_probs.uv_prob, sizeof parser->mode_probs.uv_prob);
    for (unsigned axis = 0; axis < 2; ++axis)
        memcpy(table->motion[axis], parser->mv_probs.prob[axis], sizeof parser->mv_probs.prob[axis]);
    __asm__ volatile("sfence" ::: "memory");
    munmap(map.base, map.maplen);
    return 0;
}

static int submit_picture(struct vp8_run *run, unsigned slot, bool key)
{
    uint64_t base = run->scratch_va;
    unsigned fence = run->submitted + 1;
    enum {
        CONTROL = DRF_DEF(C9B0, _SET_CONTROL_PARAMS, _CODEC_TYPE, _VP8) |
                  DRF_NUM(C9B0, _SET_CONTROL_PARAMS, _GPTIMER_ON, 1) |
                  DRF_NUM(C9B0, _SET_CONTROL_PARAMS, _ERR_CONCEAL_ON, 1) |
                  DRF_NUM(C9B0, _SET_CONTROL_PARAMS, _MBTIMER_ON, 1) |
                  DRF_NUM(C9B0, _SET_CONTROL_PARAMS, _EVENT_TRACE_LOGGING_ON, 1) |
                  DRF_DEF(C9B0, _SET_CONTROL_PARAMS, _TESTRUN_ENV, _PROD_RUN),
    };
    uint32_t control = CONTROL | DRF_NUM(C9B0, _SET_CONTROL_PARAMS, _ERROR_FRM_IDX,
                                         key ? VP8_CURR_FRAME_SFC : VP8_GOLDEN_FRAME_SFC);
    uint64_t pictures[SURFACES];
    for (unsigned i = 0; i < REFERENCES; ++i)
        pictures[i] = run->surface_va[key ? slot : run->reference[i]];
    pictures[VP8_CURR_FRAME_SFC] = run->surface_va[slot];
#define WORD(method, data) { NVC9B0_##method, (data), NVDEC_WORD }
#define ADDRESS(method, va) { NVC9B0_##method, (va), NVDEC_ADDRESS }
    const struct nvdec_method methods[] = {
        WORD(SET_APPLICATION_ID, NVC9B0_SET_APPLICATION_ID_ID_VP8),
        WORD(SET_WATCHDOG_TIMER, WATCHDOG_CYCLES),
        WORD(SET_CONTROL_PARAMS, control),
        ADDRESS(SET_DRV_PIC_SETUP_OFFSET, base + SETUP),
        ADDRESS(SET_IN_BUF_BASE_OFFSET, base + STREAM),
        ADDRESS(SET_HISTORY_OFFSET, run->context_va + HISTORY),
        ADDRESS(SET_NVDEC_STATUS_OFFSET, base + STATUS),
        WORD(SET_PICTURE_INDEX, run->submitted),
        ADDRESS(VP8_SET_PROB_DATA_OFFSET, run->context_va + PROBS),
        ADDRESS(SET_PICTURE_LUMA_OFFSET0, pictures[VP8_GOLDEN_FRAME_SFC]),
        ADDRESS(SET_PICTURE_CHROMA_OFFSET0, pictures[VP8_GOLDEN_FRAME_SFC] + TEST_UV_OFFSET),
        ADDRESS(SET_PICTURE_LUMA_OFFSET1, pictures[VP8_ALTREF_FRAME_SFC]),
        ADDRESS(SET_PICTURE_CHROMA_OFFSET1, pictures[VP8_ALTREF_FRAME_SFC] + TEST_UV_OFFSET),
        ADDRESS(SET_PICTURE_LUMA_OFFSET2, pictures[VP8_LAST_FRAME_SFC]),
        ADDRESS(SET_PICTURE_CHROMA_OFFSET2, pictures[VP8_LAST_FRAME_SFC] + TEST_UV_OFFSET),
        ADDRESS(SET_PICTURE_LUMA_OFFSET3, pictures[VP8_CURR_FRAME_SFC]),
        ADDRESS(SET_PICTURE_CHROMA_OFFSET3, pictures[VP8_CURR_FRAME_SFC] + TEST_UV_OFFSET),
        WORD(EXECUTE, DRF_DEF(C9B0, _EXECUTE, _NOTIFY, _DISABLE)),
    };
#undef ADDRESS
#undef WORD
    size_t count = sizeof methods / sizeof *methods;
    uint32_t words[PB_PICTURE_BYTES / sizeof(uint32_t)];
    int n = nvdec_encode(&run->channel->video, words, sizeof words / sizeof *words, methods, count);
    return n < 0 ? n : channel_submit_picture(run->channel, words, n, fence);
}

static void update_references(struct vp8_run *run, const GstVp8FrameHdr *header, unsigned slot)
{
    unsigned *golden = &run->reference[VP8_GOLDEN_FRAME_SFC];
    unsigned *alt = &run->reference[VP8_ALTREF_FRAME_SFC];
    unsigned *last = &run->reference[VP8_LAST_FRAME_SFC];

    /* Apply copies before refreshes, with the alternate reference copied first. */
    if (header->copy_buffer_to_alternate)
        *alt = header->copy_buffer_to_alternate == 1 ? *last : *golden;
    if (header->copy_buffer_to_golden)
        *golden = header->copy_buffer_to_golden == 1 ? *last : *alt;
    if (header->key_frame || header->refresh_alternate_frame)
        *alt = slot;
    if (header->key_frame || header->refresh_golden_frame)
        *golden = slot;
    if (header->key_frame || header->refresh_last)
        *last = slot;
}

static int decode_picture(struct vp8_run *run, const uint8_t *packet, unsigned bytes)
{
    run->result->step = "parse VP8 frame header";
    GstVp8FrameHdr hdr = {0};
    if (gst_vp8_parser_parse_frame_header(&run->parser, &hdr, packet, bytes) != GST_VP8_PARSER_OK)
        return -EINVAL;
    if ((!run->submitted && !hdr.key_frame) || hdr.version || !hdr.show_frame ||
        hdr.log2_nbr_of_dct_partitions || run->parser.segmentation.segmentation_enabled ||
        hdr.copy_buffer_to_alternate > 2 || hdr.copy_buffer_to_golden > 2 ||
        (hdr.key_frame && (hdr.width != TEST_WIDTH || hdr.height != TEST_HEIGHT ||
                           hdr.horiz_scale_code || hdr.vert_scale_code)))
        return -ENOTSUP;
    if (hdr.data_chunk_size >= bytes || hdr.first_part_size >= bytes - hdr.data_chunk_size)
        return -EINVAL;

    unsigned occupied = 0;
    if (!hdr.key_frame)
        for (unsigned i = 0; i < REFERENCES; ++i)
            occupied |= 1u << run->reference[i];
    unsigned slot = 0;
    while (occupied & (1u << slot))
        ++slot;

    uint8_t *scratch = run->scratch.ptr;
    nvdec_vp8_pic_s *desc = (void *)(scratch + SETUP);
    *desc = (nvdec_vp8_pic_s) {
        .gptimer_timeout_value = GPTIMER_CYCLES,
        .FrameWidth = TEST_WIDTH, .FrameHeight = CODED_HEIGHT,
        .keyFrame = hdr.key_frame, .version = hdr.version,
        .tileFormat = 1, /* KBL */
        .errorConcealOn = 1,
        .firstPartSize = hdr.first_part_size,
        .HistBufferSize = HISTORY_UNITS,
        .VLDBufferSize = bytes,
        .FrameStride = {TEST_WIDTH / STRIDE_UNIT, TEST_WIDTH / STRIDE_UNIT},
        .luma_bot_offset = TEST_WIDTH * LUMA_ROWS / 2 / ADDRESS_UNIT,
        .chroma_bot_offset = TEST_WIDTH * CHROMA_ROWS / 2 / ADDRESS_UNIT,
        .current_output_memory_layout = 0,
    };
    size_t payload = bytes - hdr.data_chunk_size;
    memcpy(scratch + STREAM, packet + hdr.data_chunk_size, payload);
    memset(scratch + STREAM + payload, 0, hdr.data_chunk_size);
    memset(scratch + STATUS, 0, sizeof(nvdec_status_s));

    run->result->step = "submit/wait VP8 picture";
    int rc = submit_picture(run, slot, hdr.key_frame);
    if (rc)
        return rc;
    const nvdec_status_s *status = (const void *)(scratch + STATUS);
    run->result->step = "check VP8 firmware status";
    if (status->mbs_in_error || status->error_status || status->slice_header_error_code ||
        status->mbs_correctly_decoded != (TEST_WIDTH / 16) * ((TEST_HEIGHT + 15) / 16))
        return -EIO;
    ++run->submitted;
    ++run->result->types[hdr.key_frame ? 1 : 2];
    update_references(run, &hdr, slot);
    return dmabuf_display_compare(run->display, slot, H_SURFACE + slot, run->expected, run->result);
}

static int decode_ivf(struct vp8_run *run, FILE *input)
{
    run->result->step = "read VP8 IVF header";
    uint8_t header[32], packet_header[12];
    if (fread(header, 1, sizeof header, input) != sizeof header ||
        memcmp(header, "DKIF\x00\x00\x20\x00VP80", 12))
        return -EINVAL;
    uint8_t *packet = malloc(STREAM_BYTES);
    if (!packet)
        return -ENOMEM;

    int rc = 0;
    size_t got;
    while ((got = fread(packet_header, 1, sizeof packet_header, input)) == sizeof packet_header) {
        run->result->step = "read VP8 IVF frame";
        uint32_t bytes = GST_READ_UINT32_LE(packet_header);
        if (!bytes || bytes > STREAM_BYTES || fread(packet, 1, bytes, input) != bytes) {
            rc = -EINVAL;
            break;
        }
        rc = decode_picture(run, packet, bytes);
        if (rc)
            break;
    }
    if (!rc && (got || ferror(input) || !run->submitted))
        rc = -EINVAL;
    free(packet);
    return rc;
}

#define CHECK(expr, label) do { result->step = (label); rc = (expr); if (rc) goto done; } while (0)

int vp8_test(struct channel *channel, const char *dir, const char *sample, const char *reference,
             struct decode_result *result)
{
    struct vp8_run run = {.channel = channel, .result = result};
    int rc;
    FILE *input = fixture_open(dir, sample);
    CHECK(input ? 0 : -errno, "open fixture");
    run.expected = fixture_open(dir, reference);
    CHECK(run.expected ? 0 : -errno, "open fixture");
    gst_vp8_parser_init(&run.parser);
    CHECK(channel_sysmem(channel, H_SCRATCH, SCRATCH_BYTES, &run.scratch), "allocate VP8 scratch");
    memset(run.scratch.ptr, 0, SCRATCH_BYTES);
    CHECK(channel_map(channel, H_SCRATCH, SCRATCH_BYTES, DMA_4KB | DMA_COHERENT, &run.scratch_va),
          "map VP8 scratch");
    CHECK(dmabuf_alloc_vram(channel->rm, H_CONTEXT, CONTEXT_BYTES), "allocate VP8 context VRAM");
    CHECK(initialize_context(&run), "initialize VP8 probabilities");
    CHECK(channel_map(channel, H_CONTEXT, CONTEXT_BYTES, DMA_DEFER_TLB | DMA_4KB, &run.context_va),
          "map VP8 context VRAM");
    for (unsigned i = 0; i < SURFACES; ++i) {
        CHECK(dmabuf_alloc_vram(channel->rm, H_SURFACE + i, SURFACE_BYTES), "allocate VP8 VRAM");
        CHECK(channel_map(channel, H_SURFACE + i, SURFACE_BYTES, DMA_DEFER_TLB | DMA_4KB, &run.surface_va[i]),
              "map VP8 VRAM");
    }
    CHECK(channel_invalidate(channel), "invalidate VP8 GPU TLB");
    CHECK(dmabuf_display_open(&run.display, channel, TEST_WIDTH, TEST_HEIGHT, TEST_UV_OFFSET,
                              8, SURFACES, SURFACE_BYTES, &result->display_native_modifier, true, false),
          "open VP8 EGL renderer");
    rc = decode_ivf(&run, input);
    if (rc)
        goto done;
    CHECK(!result->types[1] || !result->types[2] ? -EINVAL : 0, "check VP8 key/inter coverage");
    CHECK(fgetc(run.expected) != EOF || ferror(run.expected) ? -EIO : 0, "check VP8 reference frame count");
done:
    dmabuf_display_close(run.display);
    if (run.scratch.base)
        munmap(run.scratch.base, run.scratch.maplen);
    if (run.expected)
        fclose(run.expected);
    if (input)
        fclose(input);
    return rc;
}
