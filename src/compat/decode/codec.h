#ifndef COMPAT_CODEC_H
#define COMPAT_CODEC_H
#include "channel.h"
#include <stdio.h>

enum { TEST_WIDTH = 640, TEST_HEIGHT = 360, TEST_UV_OFFSET = 0x3c000,
       TEST_SURFACE_BYTES = 0x5a000, TEST_NV12_BYTES = TEST_WIDTH * TEST_HEIGHT * 3 / 2 };

struct decode_result {
    unsigned frames;
    unsigned segment_maps_written, displayed_segment_map_reuses;
    unsigned displayed_temporal_updates, displayed_chained_temporal_updates;
    unsigned displayed_restored_frames, displayed_restored_inter_frames;
    unsigned displayed_superres_frames, displayed_superres_inter_frames;
    unsigned displayed_grain_frames, displayed_grain_existing, displayed_grain_overlap;
    unsigned clean_frames, clean_imports;
    uint64_t clean_different;
    unsigned vp9_inter, vp9_adapted, vp9_loaded_adapted, vp9_existing;
    unsigned vp9_superframes, vp9_hidden, vp9_existing_hidden;
    unsigned vp9_segment_writes, vp9_segment_reuses, vp9_segment_temporal;
    unsigned vp9_tile_grid_displays;
    unsigned types[4];
    unsigned display_imports, display_copies;
    uint64_t display_native_modifier;
    unsigned max_delta;
    uint64_t different;
    const char *step;
};

FILE *fixture_open(const char *dir, const char *name);
int compare_tiled_420_4row_gob(FILE *reference, const void *surface, unsigned bytes_per_sample,
                              struct decode_result *result);
int mpeg2_test(struct channel *c, const char *dir, const char *sample, const char *reference,
               bool mpeg1, const char *peer, struct decode_result *result);
int mpeg4_test(struct channel *channel, const char *dir, const char *sample, const char *reference,
               bool expect_b, struct decode_result *result);
int vc1_test(struct channel *channel, const char *dir, const char *sample, const char *reference,
             struct decode_result *result);
int hevc_test(struct channel *channel, const char *dir, const char *sample, const char *reference,
              struct decode_result *result);
int h264_test(struct channel *channel, const char *dir, const char *sample, const char *reference,
              struct decode_result *result);
int vp8_test(struct channel *channel, const char *dir, const char *sample, const char *reference,
             struct decode_result *result);
enum vp9_native_mode {
    VP9_NATIVE_OFF, VP9_NATIVE_FULL, VP9_NATIVE_ZERO, VP9_NATIVE_OMIT, VP9_NATIVE_HOST
};

int vp9_test(struct channel *c, const char *dir, const char *sample, const char *reference,
             unsigned depth, bool display, enum vp9_native_mode native_mode, bool show_mismatch, struct decode_result *result);
int av1_check_plan(const char *dir, unsigned depth);
int av1_test_inter(struct channel *c, const char *dir, const char *sample, const char *reference,
                   const char *clean_reference, unsigned depth, struct decode_result *result);
int av1_test(struct channel *c, const char *dir, const char *sample, const char *reference,
             unsigned depth, struct decode_result *result);
#endif
