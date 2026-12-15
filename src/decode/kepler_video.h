#ifndef COMPAT_KEPLER_VIDEO_H
#define COMPAT_KEPLER_VIDEO_H
#include "codec.h"
#include <classes/video/nvdec_drv.h>

/* GK104 progressive 640x360. The two engines share one coherent DMA
 * mapping. Keep the communication area and intermediate ring across frames. */
enum {
    K_SETUP = 0, K_STREAM_PARAMS = 0x100, K_SLICES = 0x180,
    K_VP_SETUP = 0x2000, K_INTER_PARAMS = 0x2300, K_INTER_BYTES = 0x20000,
    K_VP_STATUS = K_INTER_PARAMS + K_INTER_BYTES,
    K_COMM = 0x30000, K_TEMP = 0x50000, K_MBHIST = 0x250000,
    K_MBHIST_BYTES = 0x1100, K_BUCKET = K_MBHIST + K_MBHIST_BYTES,
    K_RING = 0x270000, K_STREAM = 0x370000, K_STREAM_BYTES = 0x400000,
    K_WORKSPACE = K_STREAM + K_STREAM_BYTES, K_SURFACE_STRIDE = 0x60000,
    K_MAX_SURFACES = 4, K_SURFACE_HANDLE_BASE = 0x71,
};

struct dmabuf_display;

struct kepler_video {
    const char *step;
    struct channel vp;
    rm_mapping memory;
    uint64_t va;
    struct dmabuf_display *display;
    rm_mapping surfaces[K_MAX_SURFACES];
    NvHandle surface_handle[K_MAX_SURFACES];
    unsigned surface_count, width, height, uv_offset;
};

int kepler_video_open(struct kepler_video *k, struct channel *bsp, uint64_t *surfaces,
                      unsigned count, unsigned width, unsigned height, unsigned uv_offset);
void kepler_video_close(struct kepler_video *k);
int kepler_video_compare(struct kepler_video *k, unsigned slot, FILE *expected,
                         struct decode_result *result);
int kepler_video_compare_format(struct kepler_video *k, unsigned slot,
                                unsigned width, unsigned height, unsigned uv_offset,
                                FILE *expected, struct decode_result *result);
void kepler_stream_params(struct kepler_video *k, unsigned bytes, unsigned eos);
int kepler_video_submit(struct kepler_video *k, struct channel *bsp, unsigned index,
                        const uint32_t *parse, size_t parse_count,
                        const uint32_t *reconstruct, size_t reconstruct_count);

struct mpeg2_picture;
int mpeg2_kepler_submit(struct kepler_video *k, struct channel *bsp, unsigned index,
                        const struct mpeg2_picture *picture, uint64_t dest,
                        uint64_t forward, uint64_t backward);
int h264_kepler_submit(struct kepler_video *k, struct channel *bsp, unsigned index,
                       const nvdec_h264_pic_s *desc, const uint8_t *nal, size_t nal_bytes,
                       const uint64_t surfaces[2]);
int mpeg4_kepler_submit(struct kepler_video *k, struct channel *bsp, unsigned index,
                        const nvdec_mpeg4_pic_s *desc, const uint8_t *packet, size_t bytes,
                        uint64_t dest, uint64_t forward, uint64_t backward);
int vc1_kepler_submit(struct kepler_video *k, struct channel *bsp, unsigned index,
                      const nvdec_vc1_pic_s *desc, const uint8_t *packet, size_t bytes,
                      uint64_t dest, uint64_t ref);
#endif
