#ifndef NV_MSPDEC_H
#define NV_MSPDEC_H

#include "video/decoder.h"

/* GK104 MSVLD/MSPDEC and GF100 MSPPP methods from R470 submissions.
 * The published NVDEC class headers only cover the common methods. */
enum {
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

typedef struct mspdec_method {
    uint32_t offset, value;
} mspdec_method;

int mspdec_plan_nv12(const nv_decoder *dec, const nv_picture *pic,
                     const nv_surface_alloc *dst, const nv_surface_alloc *display_dst,
                     nv_decode_plan *out);
int mspdec_open(nv_decoder *dec);
int mspdec_submit(nv_decoder *dec,
                  const mspdec_method *parse, size_t parse_count,
                  const mspdec_method *reconstruct, size_t reconstruct_count,
                  const mspdec_method *present, size_t present_count);

#endif
