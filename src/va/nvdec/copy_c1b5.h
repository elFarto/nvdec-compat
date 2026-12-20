#ifndef NV_COPY_C1B5_H
#define NV_COPY_C1B5_H

#include "video/decoder.h"

int c1b5_prepare_copy(nv_decoder *dec, nv_cmd_writer *writer,
                      const nv_bindings *bindings,
                      uint32_t value);

#endif
