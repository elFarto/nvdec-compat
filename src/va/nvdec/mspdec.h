#ifndef NV_MSPDEC_H
#define NV_MSPDEC_H

#include "video/decoder.h"

/* GK104 MSVLD/MSPDEC and GF100 MSPPP methods from R470 submissions.
 * The published NVDEC class headers only cover the common methods. */
enum {
    MSVLD_CONTROL = 0x700,
    MSVLD_STREAM_PARAMS = 0x704,
    MSVLD_STREAM = 0x708,
    MSVLD_COMM = 0x70c,
    MSVLD_INDEX = 0x710,
};

enum {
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
    MSPPP_APPLICATION = 3,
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
};

int mspdec_plan_nv12(const nv_decoder *dec, const nv_picture *pic,
                     const nv_surface_alloc *dst, const nv_surface_alloc *display_dst,
                     nv_decode_plan *out);
int mspdec_open(nv_decoder *dec);
bool mspdec_probe(const rm_profile *profile, bool cross_gpu);

/* Offsets are bytes in the input mapping. temp is an absolute GPU VA. */
typedef struct mspdec_config {
    uint32_t application, codec, parse_control;
    uint32_t params, stream, comm, vp, inter, status, ring, bucket;
    uint64_t temp;
    uint32_t presentation_app, presentation_flags;
} mspdec_config;

typedef struct mspdec_batch {
    nv_cmd_writer writer;
    uint32_t words[64];
    int error;
} mspdec_batch;

typedef struct mspdec_job {
    mspdec_batch parse, reconstruct, present;
} mspdec_job;

uint32_t mspdec_ring_bytes(uint32_t width_mb, uint32_t height_mb);
uint32_t mspdec_parse_control(uint32_t codec, uint32_t count);

/* Begin builds the common packets without cross-channel semaphore waits.
 * Codecs append their own methods. Each batch retains its first error for
 * submit to check before dispatch. Submit runs the stages one at a time and
 * waits on the CPU for each stage completion before queueing the next, so a
 * Kepler channel is never left blocked in a host-semaphore acquire. */
int mspdec_begin(nv_decoder *dec, const nv_bindings *bindings,
                 const mspdec_config *config, mspdec_job *job);
void mspdec_write(mspdec_batch *batch, uint32_t method, uint32_t value);
void mspdec_address(mspdec_batch *batch, uint32_t method, uint64_t va);
void mspdec_bind_pictures(mspdec_batch *batch, uint64_t target, uint64_t forward,
                           uint64_t backward);
int mspdec_submit(nv_decoder *dec, const mspdec_job *job);

#endif
