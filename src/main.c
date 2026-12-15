#include "build_info.h"
#include "test_runner.h"
#include "rm_channel_580.h"
#include "codec.h"
#include "dmabuf.h"
#include "report.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/utsname.h>
#include <unistd.h>

struct codec_case {
    const char *name, *sample, *software_ref, *vdpau_ref;
    unsigned depth;
    bool inter;
    enum { COVERAGE_NONE, MPEG2_INTER, H264_INTER, HEVC_INTER, VC1_INTER, MPEG4_INTER, MPEG4_B, VP8_INTER, SEGMENTATION_REUSE, SEGMENTATION_TEMPORAL, LOOP_RESTORATION, SUPERRES, FILM_GRAIN_OVERLAP, VP9_KEYFRAME, VP9_INTER, VP9_DISPLAY_ORDER, VP9_SEGMENTATION, VP9_TILE_GRID } coverage;
    const char *grain_free_ref;
};

static unsigned required_suite(const struct codec_case *test)
{
    switch (test->coverage) {
    case MPEG2_INTER: return RM_TEST_MPEG12;
    case MPEG4_INTER:
    case MPEG4_B: return RM_TEST_MPEG4;
    case H264_INTER: return RM_TEST_H264;
    case HEVC_INTER: return RM_TEST_HEVC;
    case VC1_INTER: return RM_TEST_VC1;
    case VP8_INTER: return RM_TEST_VP8;
    case VP9_KEYFRAME:
    case VP9_INTER:
    case VP9_DISPLAY_ORDER:
    case VP9_SEGMENTATION:
    case VP9_TILE_GRID:
        return test->depth == 8 ? RM_TEST_VP9_8 : RM_TEST_VP9_HIGH;
    default: return RM_TEST_AV1;
    }
}

struct report_options {
    const char *dir, *peer;
    bool info_only, vdpau, vp9_display, show_mismatch;
    enum vp9_native_mode native_mode;
    bool verbose;
    unsigned timeout;
    long minor;
};

struct codec_job {
    const nv_ioctl_card_info_t *card;
    unsigned branch;
    const struct rm_profile *profile;
    const struct report_options *options;
    const struct codec_case *test;
};

static struct test_result run_codec(void *context)
{
    const struct codec_job *job = context;
    const struct report_options *opts = job->options;
    const struct codec_case *test = job->test;
    const struct rm_profile *profile = job->profile;
    const char *dir = opts->dir, *peer = opts->peer;
    bool vdpau = opts->vdpau, show_mismatch = opts->show_mismatch;
    enum vp9_native_mode native_mode = opts->native_mode;
    bool vp9_display = (opts->vp9_display || native_mode) && test->coverage == VP9_INTER;
    struct rm_device rm;
    int rc = rm_open(&rm, job->card, job->branch);
    const char *step = rm.step;
    struct channel channel = {0};
    struct decode_result result = {0};
    bool vp9_inter = test->coverage == VP9_INTER || test->coverage == VP9_DISPLAY_ORDER ||
                     test->coverage == VP9_SEGMENTATION || test->coverage == VP9_TILE_GRID;
    bool vp9 = test->coverage == VP9_KEYFRAME || vp9_inter;
    bool h264 = test->coverage == H264_INTER;
    bool hevc = test->coverage == HEVC_INTER;
    bool vc1 = test->coverage == VC1_INTER;
    bool vp8 = test->coverage == VP8_INTER;
    bool mpeg4 = test->coverage == MPEG4_INTER || test->coverage == MPEG4_B;
    bool mpeg2 = test->coverage == MPEG2_INTER;
    bool av1 = !vp9 && !(h264 || hevc || vc1 || vp8 || mpeg4 || mpeg2);
    bool direct_display = !vp9 && !profile->reconstruction_class;
    const char *reference = vdpau && test->vdpau_ref ? test->vdpau_ref : test->software_ref;
    bool explicit_display = vp9_display;
    if (vp9 && (!profile->video.vp9_firmware_parser ||
                (vdpau && test->vdpau_ref && !vp9_display))) {
        vp9_display = true;
        native_mode = VP9_NATIVE_HOST;
    }
    bool display = vp9_display || direct_display;
    bool native_display = vp9_display && native_mode != VP9_NATIVE_OFF;
    bool firmware_parser = native_display && native_mode != VP9_NATIVE_HOST;
    enum { MPEG4_SOFTWARE_MAX_RGB_DELTA = 8, MPEG2_SOFTWARE_MAX_RGB_DELTA = 9,
           MPEG2_SOFTWARE_MAX_NV12_DELTA = 5 };
    unsigned limit = 0;
    if (!vdpau && mpeg2)
        limit = display ? MPEG2_SOFTWARE_MAX_RGB_DELTA : MPEG2_SOFTWARE_MAX_NV12_DELTA;
    else if (!vdpau && mpeg4)
        limit = MPEG4_SOFTWARE_MAX_RGB_DELTA;
    if (!rc) {
        rc = channel_open(&channel, &rm, profile);
        step = channel.step;
    }
    if (!rc) {
        if (av1) {
            rc = test->inter ?
                av1_test_inter(&channel, dir, test->sample, test->software_ref,
                               test->grain_free_ref,
                               test->depth, &result) :
                av1_test(&channel, dir, test->sample, test->software_ref, test->depth, &result);
        } else if (h264) {
            rc = h264_test(&channel, dir, test->sample,
                           reference, &result);
        } else if (hevc) {
            rc = hevc_test(&channel, dir, test->sample,
                           reference, &result);
        } else if (vc1) {
            rc = vc1_test(&channel, dir, test->sample, reference, &result);
        } else if (mpeg4) {
            rc = mpeg4_test(&channel, dir, test->sample,
                            reference,
                            test->coverage == MPEG4_B, &result);
        } else if (vp8) {
            rc = vp8_test(&channel, dir, test->sample, test->software_ref, &result);
        } else if (vp9) {
            rc = vp9_test(&channel, dir, test->sample, reference,
                          test->depth, vp9_display, native_mode, show_mismatch, &result);
        } else {
            rc = mpeg2_test(&channel, dir, test->sample,
                            reference, false, peer, &result);
        }
        step = result.step;
    }
    bool skip = !peer && !explicit_display && rc == -ENOENT && step && (!strcmp(step, "open fixture") || !strcmp(step, "open AV1 reference") ||
                        !strcmp(step, "open grain-free AV1 reference") || !strcmp(step, "prepare AV1 CDF seed") ||
                        !strcmp(step, "prepare AV1 keyframe") || !strcmp(step, "parse transport stream"));
    if (!rc && !result.frames) {
        rc = -ENODATA;
        step = "verify displayed frames";
    }
    if (!rc && (display && !limit ? result.different != 0 : result.max_delta > limit)) {
        rc = -EILSEQ;
        step = "pixel comparison";
    }
    if (!rc && test->coverage == SEGMENTATION_REUSE &&
        (!result.segment_maps_written || !result.displayed_segment_map_reuses)) {
        rc = -EINVAL;
        step = "verify AV1 segmentation coverage";
    }
    /* libaom can produce a single temporal update without a chain (issue #2).
     * Only skip missing fixture coverage after checking every rendered frame. */
    if (!rc && test->coverage == SEGMENTATION_TEMPORAL && !result.displayed_temporal_updates) {
        skip = true;
        step = "fixture has no displayed AV1 temporal segmentation update";
    }
    if (!rc && test->coverage == LOOP_RESTORATION && !result.displayed_restored_inter_frames) {
        rc = -EINVAL;
        step = "verify AV1 inter-frame loop restoration coverage";
    }
    if (!rc && test->coverage == SUPERRES && !result.displayed_superres_inter_frames) {
        rc = -EINVAL;
        step = "verify AV1 inter-frame super-resolution coverage";
    }
    if (!rc && test->grain_free_ref && !result.displayed_grain_existing) {
        rc = -EINVAL;
        step = "verify AV1 film grain on a retained reconstruction";
    }
    if (!rc && test->coverage == FILM_GRAIN_OVERLAP &&
        result.displayed_grain_overlap != result.frames) {
        rc = -EINVAL;
        step = "verify AV1 film grain overlap on every displayed frame";
    }
    if (!rc && vp9_inter && firmware_parser && !result.vp9_inter) {
        rc = -EINVAL;
        step = "verify VP9 firmware parser inter pictures";
    }
    if (!rc && vp9_inter && !firmware_parser && !result.vp9_loaded_adapted) {
        rc = -EINVAL;
        step = "verify VP9 inter frame reused adapted probabilities";
    }
    if (!rc && test->coverage == VP9_DISPLAY_ORDER &&
        (!result.vp9_superframes || !result.vp9_hidden || !result.vp9_existing_hidden)) {
        rc = -EINVAL;
        step = "verify VP9 superframes and show_existing_frame of hidden pictures";
    }
    if (!rc && test->coverage == VP9_SEGMENTATION &&
        (!result.vp9_segment_writes || !result.vp9_segment_reuses || !result.vp9_segment_temporal)) {
        rc = -EINVAL;
        step = "verify VP9 segmentation map writes, reuse and temporal updates";
    }
    if (!rc && test->coverage == VP9_TILE_GRID && result.vp9_tile_grid_displays != result.frames) {
        rc = -EINVAL;
        step = "verify multiple VP9 tile rows and columns on every display";
    }
    if (!rc && peer && (result.display_imports != 1 || result.display_copies != result.frames)) {
        rc = -EIO;
        step = "verify one linear import and one copy per display";
    }
    /* Delay the verdict until the decoder and RM resources have closed. */
    uint32_t notifier[4];
    bool have_notifier = rc == -ETIMEDOUT && channel.errnote.ptr;
    if (have_notifier) {
        const volatile uint32_t *note = channel.errnote.ptr;
        for (unsigned i = 0; i < 4; ++i)
            notifier[i] = note[i];
    }
    channel_close(&channel);
    rm_close(&rm);
    printf("  %-22s %s", test->name, skip ? "SKIP" : rc ? "FAIL" : "PASS");
    if (result.frames) {
        printf(" ref=%s frames=%u", test->vdpau_ref && vdpau ? "vdpau" : av1 ? "dav1d" : (vp8 || vp9) ? "libvpx" : "ffmpeg", result.frames);
        if (!opts->verbose && !rc) {
            if (limit)
                printf(" max-%s-delta=%u/%u", display ? "rgb" : "nv12", result.max_delta, limit);
            else
                printf(" exact");
            if (display)
                printf(" EGL");
        }
    }
    if (result.frames && (opts->verbose || rc)) {
        if (display)
            printf(" diff-pixels=%" PRIu64, result.different);
        else
            printf(" diff=%" PRIu64 " max-delta=%u", result.different, result.max_delta);
        if ((mpeg2 || mpeg4) && display)
            printf(" max-rgb-delta=%u", result.max_delta);
        if (test->coverage == SEGMENTATION_REUSE)
            printf(" segment-maps-written=%u displayed-map-reuses=%u",
                   result.segment_maps_written, result.displayed_segment_map_reuses);
        if (test->coverage == SEGMENTATION_TEMPORAL)
            printf(" displayed-temporal-updates=%u chained-updates=%u",
                   result.displayed_temporal_updates, result.displayed_chained_temporal_updates);
        if (test->coverage == LOOP_RESTORATION)
            printf(" restored-frames=%u restored-inter-frames=%u",
                   result.displayed_restored_frames, result.displayed_restored_inter_frames);
        if (test->coverage == SUPERRES)
            printf(" upscaled-frames=%u upscaled-inter-frames=%u",
                   result.displayed_superres_frames, result.displayed_superres_inter_frames);
        if (test->grain_free_ref)
            printf(" grain-frames=%u grain-show-existing=%u grain-overlap=%u grain-free-frames=%u grain-free-imports=%u grain-free-diff-pixels=%" PRIu64,
                   result.displayed_grain_frames, result.displayed_grain_existing,
                   result.displayed_grain_overlap, result.clean_frames, result.clean_imports, result.clean_different);
        if (firmware_parser) {
            const char *header = native_mode == VP9_NATIVE_ZERO ? "zero" :
                                 native_mode == VP9_NATIVE_OMIT ? "omit" : "full";
            printf(" inter=%u parser=firmware header=%s", result.vp9_inter, header);
        } else if (vp9)
            printf(" parser=host inter=%u adapted=%u reused=%u show-existing=%u", result.vp9_inter,
                   result.vp9_adapted, result.vp9_loaded_adapted, result.vp9_existing);
        if (test->coverage == VP9_DISPLAY_ORDER)
            printf(" superframes=%u hidden=%u show-existing-hidden=%u", result.vp9_superframes,
                   result.vp9_hidden, result.vp9_existing_hidden);
        if (test->coverage == VP9_SEGMENTATION)
            printf(" segment-maps-written=%u map-reuses=%u temporal-updates=%u", result.vp9_segment_writes,
                   result.vp9_segment_reuses, result.vp9_segment_temporal);
        if (test->coverage == VP9_TILE_GRID)
            printf(" tile-grid-displays=%u", result.vp9_tile_grid_displays);
        if (peer)
            printf(" egl-imports=%u view=NV12 copies=%u modifier=0x%016" PRIx64 " source-modifier=0x%016" PRIx64,
                   result.display_imports, result.display_copies, UINT64_C(0), result.display_native_modifier);
        else if (display)
            printf(" egl-imports=%u view=%s modifier=0x%016" PRIx64 " kms-modifier=0x%016" PRIx64,
                   result.display_imports, (native_display || direct_display) ? "native-YUV" : "R8:linear",
                   (native_display || direct_display) ? result.display_native_modifier : UINT64_C(0), result.display_native_modifier);
        if (vc1)
            printf(" I/P/skipped=%u/%u/%u", result.types[1], result.types[2], result.types[0]);
        else if (!av1 && !vp9)
            printf(" I/P/B=%u/%u/%u limit=%u", result.types[1], result.types[2],
                   result.types[3], limit);
    }
    if (skip && !rc)
        printf(" (%s)", step);
    else if (rc)
        printf(" (%s: %s)", step ? step : "setup", rc == -EILSEQ ? "pixel mismatch" : rm_error(rc));
    if (have_notifier)
        printf(" notifier=%08x/%08x/%08x/%08x", notifier[0], notifier[1], notifier[2], notifier[3]);
    putchar('\n');
    return (struct test_result){
        .status = skip ? TEST_SKIP : rc ? TEST_FAIL : TEST_PASS,
        .frames = result.frames,
    };
}

static void usage(const char *app)
{
    printf("Usage: %s [--info-only] [--verbose] [--timeout SECONDS] [--interop RENDER_NODE] [--samples DIR] [--minor N] [--vdpau-reference] [--vp9-display | --vp9-native-display | --vp9-native-zero-header | --vp9-native-omit-header | --vp9-native-host | --vp9-show-mismatch]\n", app);
}

struct plan_job {
    const char *dir;
    unsigned depth;
};

static struct test_result run_plan(void *context)
{
    const struct plan_job *plan = context;
    int rc = av1_check_plan(plan->dir, plan->depth);
    if (rc)
        printf("  AV1 %u-bit stream plan %s (%s)\n", plan->depth,
               rc == -ENOENT ? "SKIP" : "FAIL", rm_error(rc));
    return (struct test_result){ .status = rc == -ENOENT ? TEST_SKIP : rc ? TEST_FAIL : TEST_PASS };
}

static void print_counts(const char *label, struct test_counts counts)
{
    printf("    %-12s %u passed, %u failed, %u skipped", label, counts.passed,
           counts.failed, counts.skipped);
    if (counts.frames)
        printf(", %u frames", counts.frames);
    putchar('\n');
}

static int run_report(const struct report_options *options)
{
    const char *dir = options->dir;
    bool info_only = options->info_only;
    long minor = options->minor;
    struct utsname system;
    printf("nvdec-compat 2");
    if (!uname(&system))
        printf(" | %s %s %s", system.sysname, system.release, system.machine);
    putchar('\n');
    printf("Build  project=%s open-gpu-doc=%s open-gpu-kernel-modules=%s\n",
           PROJECT_REVISION, GPU_DOC_REVISION, GPU_KERNEL_REVISION);
    int fd = open("/dev/nvidiactl", O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        printf("RM discovery FAIL (%s)\nOverall FAIL (inventory unavailable)\n", rm_error(-errno));
        return 1;
    }
    nv_ioctl_rm_api_version_t version = { .cmd = NV_RM_API_VERSION_CMD_QUERY };
    nv_ioctl_card_info_t cards[NV_MAX_DEVICES] = {0};
    int rc = rm_discover(fd, &version, cards);
    close(fd);
    if (rc) {
        printf("RM discovery FAIL (%s)\nOverall FAIL (inventory unavailable)\n", rm_error(rc));
        return 1;
    }
    version.versionString[sizeof version.versionString - 1] = '\0';
    unsigned branch = 0;
    sscanf(version.versionString, "%u", &branch);
    printf("driver=%s RM-version-reply=%u\n", branch ? version.versionString : "unknown", version.reply);
    unsigned found = 0, failures = 0, passed = 0, skipped = 0;
    if (!info_only)
        printf("Tests  mode=%s timeout=%us per test\n", options->peer ? "interop" :
               options->vdpau ? "VDPAU references" : "standard", options->timeout);
    for (unsigned i = 0; i < NV_MAX_DEVICES; ++i) {
        const nv_ioctl_card_info_t *card = &cards[i];
        if (!card->valid || (minor >= 0 && card->minor_number != (unsigned long)minor))
            continue;
        ++found;
        putchar('\n');
        struct test_counts decode = {0}, plans = {0};
        struct test_result dma = {0};
        bool ran_dma = false;
        unsigned errors = 0;
        struct rm_device rm;
        rc = rm_open(&rm, card, branch);
        if (rc) {
            const nv_pci_info_t *pci = &card->pci_info;
            printf("GPU %u %04x:%02x:%02x.%u [%04x:%04x] id=%08x inventory %s (%s: %s)\n",
                   card->minor_number, pci->domain, pci->bus, pci->slot, pci->function,
                   pci->vendor_id, pci->device_id, card->gpu_id, rc == -ENOTSUP ? "SKIP" : "FAIL",
                   rm.step, rm_error(rc));
            errors = rc != -ENOTSUP;
        } else {
            struct gpu_info gpu = {0};
            report_gpu(&rm, &gpu, info_only || options->verbose);
            const struct rm_profile profile = rm_select_profile(&gpu, branch);
            enum rm_channel_abi abi = rm_channel_abi_for_branch(branch);
            if (profile.fifo)
                printf("  RM fifo=%04x decoder=%04x engine=%#x channel-abi=%s submission=%s\n",
                       profile.fifo, profile.decoder, profile.engine,
                       abi == RM_CHANNEL_470 ? "R470" : abi == RM_CHANNEL_580 ? "R580" :
                       abi == RM_CHANNEL_610 ? "R610" : "unknown",
                       !profile.suite ? "disabled" : profile.usermode ? "token" : "GPPut");
            if (profile.reconstruction_class)
                printf("  MSVLD + MSPDEC (%04x)  NV12 readback, DMA-BUF/EGL untested\n",
                       profile.reconstruction_class);
            if (options->peer && !profile.copy_class) {
                printf("  interop FAIL (no verified copy engine on this profile)\n");
                ++errors;
            } else if (info_only || profile.suite == RM_NO_CODECS) {
                printf("  suite SKIP (%s)\n", info_only ? "info only" :
                       abi == RM_CHANNEL_UNKNOWN ? "unknown driver branch" : "unsupported classes or engine");
            } else {
                static const struct codec_case cases[] = {
                    { "MPEG-2 I/P", "mpeg2-ip.ts", "mpeg2-ip.nv12", "mpeg2-ip.vdpau.nv12", 8, true, MPEG2_INTER, NULL },
                    { "H.264 I/P", "h264-ip.h264", "h264-ip.nv12", "h264-ip.vdpau.nv12", 8, true, H264_INTER, NULL },
                    { "HEVC I/P", "hevc-ip.hevc", "hevc-ip.nv12", "hevc-ip.vdpau.nv12", 8, true, HEVC_INTER, NULL },
                    { "VC-1 I/P", "vc1-ip.vc1", "vc1-ip.nv12", "vc1-ip.vdpau.nv12", 8, true, VC1_INTER, NULL },
                    { "MPEG-4 I/P", "mpeg4-ip.m4v", "mpeg4-ip.nv12", "mpeg4-ip.vdpau.nv12", 8, true, MPEG4_INTER, NULL },
                    { "MPEG-4 I/P/B", "mpeg4-ipb.m4v", "mpeg4-ipb.nv12", "mpeg4-ipb.vdpau.nv12", 8, true, MPEG4_B, NULL },
                    { "VP8 key/inter", "vp8-ip.ivf", "vp8-ip.nv12", NULL, 8, true, VP8_INTER, NULL },
                    { "MPEG-2 I/P/B", "mpeg2-ipb.ts", "mpeg2-ipb.nv12", "mpeg2-ipb.vdpau.nv12", 8, true, MPEG2_INTER, NULL },
                    { "AV1 8-bit keyframe", "av1-key.ivf", "av1-key.nv12", NULL, 8, false, COVERAGE_NONE, NULL },
                    { "AV1 10-bit keyframe", "av1-key-10bit.ivf", "av1-key-10bit.p010", NULL, 10, false, COVERAGE_NONE, NULL },
                    { "AV1 10-bit key q3", "av1-key-10bit-q3.ivf", "av1-key-10bit-q3.p010", NULL, 10, false, COVERAGE_NONE, NULL },
                    { "AV1 8-bit moving", "av1-inter-8bit.ivf", "av1-inter-8bit.raw", NULL, 8, true, COVERAGE_NONE, NULL },
                    { "AV1 10-bit moving", "av1-inter-10bit.ivf", "av1-inter-10bit.raw", NULL, 10, true, COVERAGE_NONE, NULL },
                    { "AV1 segmentation", "av1-segmentation.ivf", "av1-segmentation.raw", NULL, 8, true, SEGMENTATION_REUSE, NULL },
                    { "AV1 temporal seg", "av1-segmentation-temporal.ivf", "av1-segmentation-temporal.raw", NULL, 8, true, SEGMENTATION_TEMPORAL, NULL },
                    { "AV1 loop restoration", "av1-restoration.ivf", "av1-restoration.raw", NULL, 8, true, LOOP_RESTORATION, NULL },
                    { "AV1 super-resolution", "av1-superres.ivf", "av1-superres.raw", NULL, 8, true, SUPERRES, NULL },
                    { "AV1 film grain", "av1-grain.ivf", "av1-grain.raw", NULL, 8, true, COVERAGE_NONE, "av1-grain-clean.raw" },
                    { "AV1 10-bit grain", "av1-grain-10bit.ivf", "av1-grain-10bit.raw", NULL, 10, true, FILM_GRAIN_OVERLAP, "av1-grain-10bit-clean.raw" },
                    { "VP9 8-bit keyframe", "vp9-key.ivf", "vp9-key.nv12", "vp9-key.vdpau.nv12", 8, false, VP9_KEYFRAME, NULL },
                    { "VP9 8-bit moving", "vp9-inter.ivf", "vp9-inter.nv12", "vp9-inter.vdpau.nv12", 8, true, VP9_INTER, NULL },
                    { "VP9 display order", "vp9-display-order.ivf", "vp9-display-order.nv12", "vp9-display-order.vdpau.nv12", 8, true, VP9_DISPLAY_ORDER, NULL },
                    { "VP9 segmentation", "vp9-segmentation.ivf", "vp9-segmentation.nv12", "vp9-segmentation.vdpau.nv12", 8, true, VP9_SEGMENTATION, NULL },
                    { "VP9 multi-tile", "vp9-tiles.ivf", "vp9-tiles.nv12", "vp9-tiles.vdpau.nv12", 8, true, VP9_TILE_GRID, NULL },
                    { "VP9 10-bit moving", "vp9-inter-10bit.ivf", "vp9-inter-10bit.p010", NULL, 10, true, VP9_INTER, NULL },
                    { "VP9 12-bit moving", "vp9-inter-12bit.ivf", "vp9-inter-12bit.p012", NULL, 12, true, VP9_INTER, NULL },
                };
                bool split = profile.reconstruction_class != 0;
                bool ready = true;
                if (!split) {
                    struct drm_preflight check = { &rm, options->peer };
                    struct test_result drm = run_isolated("DRM preflight", options->timeout,
                                                          dmabuf_preflight, &check);
                    ready = drm.status == TEST_PASS;
                    errors += drm.status == TEST_FAIL;
                }
                if (ready)
                    puts("\n  Decode");
                else {
                    puts("  Decode and EGL SKIP (DRM preflight). NVDEC trace capture can still run.");
                    dma.status = TEST_SKIP;
                }
                unsigned outside_profile = 0;
                for (size_t j = 0; j < sizeof cases / sizeof *cases; ++j) {
                    const struct codec_case *test = &cases[j];
                    if (options->peer && test->coverage != MPEG2_INTER)
                        continue;
                    if (!ready) {
                        ++decode.skipped;
                        continue;
                    }
                    if (!(profile.suite & required_suite(test))) {
                        ++outside_profile;
                        ++decode.skipped;
                        if (options->verbose)
                            printf("  %-22s SKIP (outside decoder profile)\n", test->name);
                        continue;
                    }
                    struct codec_job job = { card, branch, &profile, options, test };
                    count_result(&decode, run_isolated(test->name, options->timeout, run_codec, &job));
                }
                if (outside_profile && !options->verbose)
                    printf("  SKIP %u tests outside decoder profile (see --verbose)\n", outside_profile);
                if (!options->peer && (profile.suite & RM_TEST_AV1)) {
                    puts("\n  Validation");
                    for (unsigned depth = 8; depth <= 10; depth += 2) {
                        struct plan_job plan = { dir, depth };
                        char name[32];
                        snprintf(name, sizeof name, "AV1 %u-bit stream plan", depth);
                        count_result(&plans, run_isolated(name, options->timeout, run_plan, &plan));
                    }
                }
                if (!options->peer && !split) {
                    ran_dma = true;
                    if (ready) {
                        putchar('\n');
                        dma = run_isolated("DMA-BUF", options->timeout, dmabuf_tests, &rm);
                    }
                }
            }
        }
        rm_close(&rm);
        errors += decode.failed + plans.failed + (dma.status == TEST_FAIL);
        unsigned missing = decode.skipped + plans.skipped + (dma.status == TEST_SKIP);
        printf("\n  GPU %u summary  %s\n", card->minor_number,
               summary_status(decode.passed, errors, missing));
        if (decode.passed || decode.failed || decode.skipped)
            print_counts("Decode", decode);
        if (plans.passed || plans.failed || plans.skipped)
            print_counts("Validation", plans);
        if (ran_dma) {
            printf("    DMA-BUF      %s", dma.status == TEST_FAIL ? "FAIL" :
                   dma.status == TEST_SKIP ? "SKIP" : "PASS");
            if (dma.dma.formats)
                printf("  %u/%u exported, %u imported, %u unadvertised rejections, %u skipped",
                       dma.dma.exported, dma.dma.formats, dma.dma.imported, dma.dma.rejected, dma.dma.skipped);
            putchar('\n');
        }
        failures += errors;
        passed += decode.passed;
        skipped += missing + !decode.passed;
    }
    if (!found) {
        puts("No matching NVIDIA GPU");
        ++failures;
    }
    printf("\nOverall %s  GPUs=%u failures=%u\n", summary_status(passed, failures, skipped),
           found, failures);
    return failures != 0;
}

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    struct report_options options = { .dir = "samples/compat", .minor = -1, .timeout = 30 };
    for (int i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "--info-only"))
            options.info_only = true;
        else if (!strcmp(argv[i], "--verbose"))
            options.verbose = true;
        else if (!strcmp(argv[i], "--timeout") && i + 1 < argc) {
            char *end;
            long seconds = strtol(argv[++i], &end, 10);
            if (*end || seconds < 1 || seconds > 86400) {
                usage(argv[0]);
                return 2;
            }
            options.timeout = seconds;
        } else if (!strcmp(argv[i], "--interop") && i + 1 < argc)
            options.peer = argv[++i];
        else if (!strcmp(argv[i], "--vdpau-reference"))
            options.vdpau = true;
        else if (!strcmp(argv[i], "--vp9-display"))
            options.vp9_display = true;
        else if (!strcmp(argv[i], "--vp9-native-display"))
            options.native_mode = VP9_NATIVE_FULL;
        else if (!strcmp(argv[i], "--vp9-native-zero-header"))
            options.native_mode = VP9_NATIVE_ZERO;
        else if (!strcmp(argv[i], "--vp9-native-omit-header"))
            options.native_mode = VP9_NATIVE_OMIT;
        else if (!strcmp(argv[i], "--vp9-native-host"))
            options.native_mode = VP9_NATIVE_HOST;
        else if (!strcmp(argv[i], "--vp9-show-mismatch")) {
            options.native_mode = VP9_NATIVE_FULL;
            options.show_mismatch = true;
        } else if (!strcmp(argv[i], "--samples") && i + 1 < argc)
            options.dir = argv[++i];
        else if (!strcmp(argv[i], "--minor") && i + 1 < argc) {
            char *end;
            const char *value = argv[++i];
            errno = 0;
            options.minor = strtol(value, &end, 10);
            if (end == value || *end || errno || options.minor < 0 || options.minor > UINT32_MAX) {
                usage(argv[0]);
                return 2;
            }
        } else {
            usage(argv[0]);
            return strcmp(argv[i], "--help") ? 2 : 0;
        }
    }

    if (options.peer && (options.info_only || options.vp9_display || options.native_mode)) {
        usage(argv[0]);
        return 2;
    }
    return run_report(&options);
}
