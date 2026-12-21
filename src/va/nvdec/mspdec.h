#ifndef NV_MSPDEC_H
#define NV_MSPDEC_H

#include "video/decoder.h"

/* GK104 MSVLD/MSPDEC and GF100 MSPPP methods from R470 submissions.
 * The published NVDEC class headers only cover the common methods. */
enum {
    MSVLD_H264_SETUP = 0x400,
    MSVLD_H264_INTER = 0x404,
    MSVLD_H264_INTER_BYTES = 0x408,
    MSVLD_H264_RING = 0x40c,
    MSVLD_H264_RING_BYTES = 0x410,
    MSVLD_H264_MBHIST = 0x414,
    MSVLD_H264_MBHIST_BYTES = 0x418,
    MSVLD_VC1_SETUP = 0x500,
    MSVLD_VC1_INTER = 0x504,
    MSVLD_VC1_RING = 0x508,
    MSVLD_VC1_RING_BYTES = 0x50c,
    MSVLD_VC1_BUCKET = 0x510,
    MSVLD_VC1_BUCKET_BYTES = 0x514,
    MSVLD_MPEG2_SETUP = 0x600,
    MSVLD_MPEG2_INTER = 0x604,
    MSVLD_MPEG2_RING = 0x608,
    MSVLD_MPEG2_RING_BYTES = 0x60c,
    MSVLD_CONTROL = 0x700,
    MSVLD_STREAM_PARAMS = 0x704,
    MSVLD_STREAM = 0x708,
    MSVLD_COMM = 0x70c,
    MSVLD_INDEX = 0x710,
};

enum {
    MSPDEC_H264_SLOT3 = 0x400,
    MSPDEC_H264_SLICES = 0x438,
    MSPDEC_CONTROL = 0x700,
    MSPDEC_INDEX = 0x704,
    MSPDEC_STATUS = 0x708,
    MSPDEC_SETUP = 0x710,
    MSPDEC_INTER = 0x714,
    MSPDEC_RING = 0x718,
    MSPDEC_TEMP = 0x71c,
    MSPDEC_BUCKET = 0x720,
    MSPDEC_COMM = 0x724,
    MSPDEC_TARGET = 0x72c,
    MSPDEC_FORWARD = 0x730,
    MSPDEC_BACKWARD = 0x734,
};

enum {
    MSPPP_SETUP = 0x400,
    MSPPP_VC1_RANGE_MAP = 0x500,
    MSPPP_OUTPUT_LAYOUT = 0x700,
    MSPPP_INPUT_LAYOUT = 0x704,
    MSPPP_IN_Y_TOP = 0x708,
    MSPPP_IN_Y_BOTTOM = 0x70c,
    MSPPP_IN_UV_TOP = 0x710,
    MSPPP_IN_UV_BOTTOM = 0x714,
    MSPPP_OUT_Y_TOP = 0x718,
    MSPPP_OUT_Y_BOTTOM = 0x71c,
    MSPPP_OUT_UV_TOP = 0x720,
    MSPPP_OUT_UV_BOTTOM = 0x724,
    MSPPP_INDEX = 0x734,
    MSPPP_FLAGS = 0x738,
    MSPPP_COMM = 0x73c,
};

typedef struct mspdec_method {
    uint32_t offset, value;
} mspdec_method;

int mspdec_plan_nv12(const nv_decoder *dec, const nv_picture *pic,
                     const nv_surface_alloc *dst, const nv_surface_alloc *display_dst,
                     nv_decode_plan *out);
int mspdec_open(nv_decoder *dec);
bool mspdec_probe(const rm_profile *profile, bool cross_gpu);

/* Shared MSVLD/MSPDEC job. Offsets are bytes from the input mapping,
 * except for the absolute GPU address of the persistent temporary data. */
typedef struct mspdec_job {
    uint32_t application, codec, parse_control, range_map;
    uint32_t setup, params, stream, comm, vp, inter, status;
    uint32_t ring, ring_bytes, bucket, parse_bucket_bytes;
    uint64_t temp, forward, backward;
    const uint64_t *slots; /* H.264 only, current picture and 16 references */
    uint32_t inter_bytes, slices;
} mspdec_job;

uint32_t mspdec_ring_bytes(uint32_t width_mb, uint32_t height_mb);
uint32_t mspdec_parse_control(uint32_t codec, uint32_t count);
int mspdec_submit(nv_decoder *dec, const nv_bindings *bindings, const mspdec_job *job);

#endif
