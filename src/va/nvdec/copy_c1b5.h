#ifndef NV_COPY_C1B5_H
#define NV_COPY_C1B5_H

#include "video/decoder.h"

bool nv_copy_class_supported(uint32_t copy_class);
bool c1b5_supports_nv12(const rm_profile* profile, const nv_surface_alloc* dst);
int c1b5_prepare_copy(nv_decoder* dec, nv_cmd_writer* writer, const nv_bindings* bindings, uint32_t value);

#endif
