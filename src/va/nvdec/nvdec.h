#ifndef NV_NVDEC_H
#define NV_NVDEC_H

#include "video/decoder.h"

enum { NVDEC_SUBCHANNEL = 2 };
enum { NVDEC_DECODED, NVDEC_COPIED };

int nvdec_open(nv_decoder *dec, uint32_t application);
int nvdec_submit(nv_decoder *dec, const nv_cmd_writer *writer,
                 const nv_bindings *bindings);
int nvdec_method(nv_cmd_writer *writer, uint32_t method, uint32_t value);

#endif
