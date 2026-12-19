#ifndef NV_COPY_PASCAL_H
#define NV_COPY_PASCAL_H

#include "decoder.h"

int nv_pascal_prepare_copy(nv_decoder *dec, nv_cmd_writer *writer,
                           const nv_surface *surface, const nv_layout *layout,
                           uint32_t value);

#endif
