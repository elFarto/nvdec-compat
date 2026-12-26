#ifndef NV_NVDEC_H
#define NV_NVDEC_H

#include "video/decoder.h"

enum { NVDEC_SUBCHANNEL = 2 };
enum { NVDEC_DECODED, NVDEC_COPIED };

bool nvdec_probe_nv12(const rm_profile* profile, bool cross_gpu);
int nvdec_plan_semiplanar(const nv_decoder* dec, const nv_picture* pic, const nv_surface_alloc* dst, const nv_surface_alloc* display_dst,
                          uint32_t fourcc, nv_decode_plan* out);
int nvdec_plan_semiplanar_max(const nv_decoder* dec, const nv_picture* pic, const nv_surface_alloc* dst, const nv_surface_alloc* display_dst,
                              uint32_t fourcc, uint8_t max_gob_height, nv_decode_plan* out);
int nvdec_plan_444(const nv_decoder* dec, const nv_picture* pic, const nv_surface_alloc* dst, const nv_surface_alloc* display_dst,
                   uint8_t bit_depth, nv_decode_plan* out);
int nvdec_plan_nv12(const nv_decoder* dec, const nv_picture* pic, const nv_surface_alloc* dst, const nv_surface_alloc* display_dst, nv_decode_plan* out);
int nvdec_plan_display(const nv_decoder* dec, const nv_picture* pic, const nv_surface_alloc* dst, const nv_surface_alloc* display_dst,
                       uint32_t fourcc, nv_decode_plan* out);
int nvdec_plan_display_nv12(const nv_decoder* dec, const nv_picture* pic, const nv_surface_alloc* dst, const nv_surface_alloc* display_dst,
                            nv_decode_plan* out);
int nvdec_open(nv_decoder* dec, uint32_t application);
int nvdec_open_desc(nv_decoder* dec, uint32_t application, const nv_channel_desc* desc);
int nvdec_submit(nv_decoder* dec, const nv_cmd_writer* writer, const nv_bindings* bindings);
int nvdec_method(nv_cmd_writer* writer, uint32_t method, uint32_t value);
int nvdec_address(nv_cmd_writer* writer, uint32_t method, uint64_t address, bool wide);

#endif
