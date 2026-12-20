#ifndef NV_MSPDEC_H
#define NV_MSPDEC_H

#include "video/decoder.h"

typedef struct mspdec_method {
    uint32_t offset, value;
} mspdec_method;

int mspdec_plan_nv12(const nv_decoder *dec, const nv_picture *pic,
                     const nv_surface_alloc *dst, nv_decode_plan *out);
int mspdec_open(nv_decoder *dec);
int mspdec_submit(nv_decoder *dec,
                  const mspdec_method *parse, size_t parse_count,
                  const mspdec_method *reconstruct, size_t reconstruct_count,
                  const mspdec_method *present, size_t present_count);

#endif
