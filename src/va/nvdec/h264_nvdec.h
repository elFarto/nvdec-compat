#ifndef NV_H264_NVDEC_H
#define NV_H264_NVDEC_H

#include "video/decoder.h"

typedef struct h264_workspace {
    uint32_t history_units, mbhist_bytes;
    uint64_t coloc_offset, bytes;
} h264_workspace;

h264_workspace h264_nvdec_workspace(unsigned width_mb, unsigned height_mb, unsigned slots);

extern const nv_decoder_ops nv_h264_nvdec_ops;

#endif
