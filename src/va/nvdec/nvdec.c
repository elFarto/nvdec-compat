#include "nvdec.h"
#include "copy.h"
#include "layout.h"
#include "rm/video_classes.h"

#include <drm_fourcc.h>
#include <errno.h>
#include <string.h>

#include <class/cl2080.h>
#include <classes/video/clc9b0.h>

int nvdec_check_status(const nvdec_status_check* check) {
   if (!check || !check->status) {
      return -EINVAL;
   }
   const nvdec_status_s* status = check->status;
   if (status->mbs_in_error || status->slice_header_error_code || (status->error_status && !(check->allow_error8 && status->error_status == 8))) {
      return -EIO;
   }
   if (check->require_nonzero && !status->mbs_correctly_decoded) {
      return -EIO;
   }
   if (check->check_expected && !check->skip_expected && status->mbs_correctly_decoded != check->expected) {
      return -EIO;
   }
   return 0;
}

bool nvdec_probe_nv12(const rm_profile* profile, bool cross_gpu) {
   if (!rm_profile_supports_fourcc(profile, DRM_FORMAT_NV12) || profile->reconstruction_class || (cross_gpu && !nv_copy_class_supported(profile->copy_class))) {
      return false;
   }
   switch (profile->decoder) {
      case NVC1B0_VIDEO_DECODER:
      case NVC2B0_VIDEO_DECODER:
      case NVC3B0_VIDEO_DECODER:
      case NVC4B0_VIDEO_DECODER:
      case NVC6B0_VIDEO_DECODER:
      case NVC7B0_VIDEO_DECODER:
      case NVC9B0_VIDEO_DECODER:
      case NVB8B0_VIDEO_DECODER:
      case NVCFB0_VIDEO_DECODER:
         return true;
      default:
         return false;
   }
}

static bool direct_references_compatible(const nv_decoder* dec, const nv_picture* pic, const nv_surface_alloc* dst) {
   if (!dec || !dec->ops || !dec->ops->reference_compatible) {
      return true;
   }
   for (unsigned i = 0; i < NV_MAX_REFERENCES; ++i) {
      const nv_surface* ref = pic->refs[i];
      if (ref && ref->decode && !dec->ops->reference_compatible(dst, &ref->decode->spec)) {
         return false;
      }
   }
   return true;
}

int nvdec_plan_semiplanar_max(const nv_decoder* dec, const nv_picture* pic, const nv_surface_alloc* dst, const nv_surface_alloc* display_dst,
                              uint32_t fourcc, uint8_t max_gob_height, nv_decode_plan* out) {
   if (!pic || !dst || !out || display_dst) {
      return -ENOTSUP;
   }
   const nv_layout* layout = &dst->layout;
   if (!fourcc || layout->fourcc != fourcc || !nv_decode_yuv_layout(pic, dst)) {
      return -ENOTSUP;
   }
   if (layout->image_kind == NV_IMAGE_BLOCK_LINEAR) {
      uint8_t h = 0;
      if (!nv_nvidia_block_modifier_h(layout->modifier, &h) || !h || h != layout->gob_height || h > 5) {
         return -ENOTSUP;
      }
      if (dst->placement.kind == RM_MEMORY_KIND_LOCAL && !nv_decode_local_modifier_matches(dec, layout)) {
         return -ENOTSUP;
      }
      uint32_t block_rows = 8u << h;
      if (layout->planes[0].padded_rows % block_rows || layout->planes[1].padded_rows % block_rows) {
         return -ENOTSUP;
      }
      /* Modern NVDEC can program a range of GOB heights in its picture
       * descriptor. Direct sharing also requires matching reference layouts. */
      bool direct = dst->placement.kind == RM_MEMORY_KIND_LOCAL && (dst->placement.memory_flags & RM_MEMORY_BLOCK_LINEAR) &&
                    h <= max_gob_height && !(layout->planes[0].offset & 255) && !(layout->planes[1].offset & 255) &&
                    (pic->part == NV_FRAME || (!(layout->planes[0].padded_rows % (2 * block_rows)) &&
                                               !(layout->planes[1].padded_rows % (2 * block_rows)))) &&
                    direct_references_compatible(dec, pic, dst);
      if (direct) {
         *out = (nv_decode_plan){.reconstruction = *dst, .output = NV_OUTPUT_DIRECT};
         return 0;
      }
   } else if (layout->image_kind != NV_IMAGE_LINEAR || (dst->placement.memory_flags & RM_MEMORY_BLOCK_LINEAR) ||
              layout->modifier != DRM_FORMAT_MOD_LINEAR) {
      return -ENOTSUP;
   }
   if (!(fourcc == DRM_FORMAT_NV12 || nv_format_is_444_semiplanar(fourcc)) || !dec || !dec->dev ||
       !nv_copy_supports_semiplanar(&dec->dev->profile, dst)) {
      return -ENOTSUP;
   }
   nv_surface_alloc private;
   if (nv_decode_private_layout_from(dec, layout, fourcc, &private)) {
      return -ENOTSUP;
   }
   *out = (nv_decode_plan){
       .reconstruction = private,
       .output = NV_OUTPUT_COPY,
   };
   return 0;
}

int nvdec_plan_semiplanar(const nv_decoder* dec, const nv_picture* pic, const nv_surface_alloc* dst, const nv_surface_alloc* display_dst,
                          uint32_t fourcc, nv_decode_plan* out) {
   return nvdec_plan_semiplanar_max(dec, pic, dst, display_dst, fourcc, 5, out);
}

int nvdec_plan_444(const nv_decoder* dec, const nv_picture* pic, const nv_surface_alloc* dst, const nv_surface_alloc* display_dst,
                   uint8_t bit_depth, nv_decode_plan* out) {
   if (!dec || !pic || !dst || !out || display_dst) {
      return -ENOTSUP;
   }
   uint32_t surface_fourcc = nv_fourcc_for_444_surface_depth(bit_depth);
   uint32_t decode_fourcc = nv_fourcc_for_444_decode_depth(bit_depth);
   if (!surface_fourcc || !decode_fourcc || dst->layout.fourcc != surface_fourcc ||
       !nv_layout_covers(&dst->layout, pic->coded.width, pic->coded.height) || !nv_copy_supports_444_planar(&dec->dev->profile, dst)) {
      return -ENOTSUP;
   }
   nv_surface_alloc private;
   if (nv_decode_private_layout_from(dec, &dst->layout, decode_fourcc, &private)) {
      return -ENOTSUP;
   }
   *out = (nv_decode_plan){
       .reconstruction = private,
       .output = NV_OUTPUT_COPY,
   };
   return 0;
}

int nvdec_plan_nv12(const nv_decoder* dec, const nv_picture* pic, const nv_surface_alloc* dst, const nv_surface_alloc* display_dst, nv_decode_plan* out) {
   return nvdec_plan_semiplanar(dec, pic, dst, display_dst, DRM_FORMAT_NV12, out);
}

int nvdec_plan_display(const nv_decoder* dec, const nv_picture* pic, const nv_surface_alloc* dst, const nv_surface_alloc* display_dst,
                       uint32_t fourcc, nv_decode_plan* out) {
   int rc = nvdec_plan_semiplanar(dec, pic, display_dst ? display_dst : dst, NULL, fourcc, out);
   if (rc) {
      return rc;
   }
   out->display = out->reconstruction;
   if (!display_dst) {
      /* One client image. Only the transformed pixels are exported. */
      out->reconstruction = nv_decode_private_image(dec, &dst->layout, NV_IMAGE_BLOCK_LINEAR);
      return 0;
   }

   /* A second client ID gives the clean image its own export contract. */
   nv_decode_plan clean;
   rc = nvdec_plan_semiplanar(dec, pic, dst, NULL, fourcc, &clean);
   if (!rc) {
      out->reconstruction = clean.reconstruction;
      out->clean_output = clean.output;
   }
   return rc;
}

int nvdec_plan_display_nv12(const nv_decoder* dec, const nv_picture* pic, const nv_surface_alloc* dst, const nv_surface_alloc* display_dst,
                            nv_decode_plan* out) {
   return nvdec_plan_display(dec, pic, dst, display_dst, DRM_FORMAT_NV12, out);
}

int nvdec_method(nv_cmd_writer* writer, uint32_t method, uint32_t value) {
   return channel_write_packet(writer, NVDEC_SUBCHANNEL, method, &value, 1);
}

int nvdec_address(nv_cmd_writer* writer, uint32_t method, uint64_t address, bool wide) {
   if (address & 255) {
      return -EINVAL;
   }
   uint64_t value = address >> 8;
   if (!wide) {
      if (value > UINT32_MAX) {
         return -EOVERFLOW;
      }
      return nvdec_method(writer, method, (uint32_t)value);
   }
   uint32_t words[2] = {(uint32_t)value, (uint32_t)(value >> 32)};
   return channel_write_nonincr(writer, NVDEC_SUBCHANNEL, method, words, 2);
}

int nvdec_open_desc(nv_decoder* dec, uint32_t application, const nv_channel_desc* desc) {
   rm_device* dev = dec->dev;
   int rc = channel_create(&dec->channel, dev, desc ? desc : &(nv_channel_desc){0});
   if (rc) {
      return rc;
   }
   rc = rm_semaphore_create(&dec->done, dev, NVDEC_CLEARED + 1);
   if (rc) {
      return rc;
   }
   NV_NVDEC_ALLOCATION_PARAMETERS params = {
       .size = sizeof params,
       .engineInstance = NV2080_ENGINE_TYPE_NVDEC_IDX(dev->profile.engine),
   };
   rc = channel_set_engine(dec->channel, NVDEC_SUBCHANNEL, dev->profile.decoder, &params, sizeof params, NULL);
   if (rc) {
      return rc;
   }

   uint32_t words[4];
   nv_cmd_writer writer;
   channel_writer_init(&writer, words, 4);
   rc = nvdec_method(&writer, NVC9B0_SET_APPLICATION_ID, application);
   if (!rc) {
      rc = nvdec_method(&writer, NVC9B0_SET_WATCHDOG_TIMER, 0x0fffffff);
   }
   return rc ? rc : channel_submit(dec->channel, words, writer.count);
}

int nvdec_open(nv_decoder* dec, uint32_t application) {
   return nvdec_open_desc(dec, application, NULL);
}

static int full_copy_rect(const nv_image_view* view, nv_rect* rect) {
   if (!view->layout) {
      return -EINVAL;
   }
   *rect = (nv_rect){
       .x = 0,
       .y = 0,
       .width = view->layout->width,
       .height = view->layout->height,
   };
   return 0;
}

static int build_copy_regions(const nv_bindings* bindings, nv_copy_region* regions, unsigned* count) {
   *count = 0;
   bool copy_display = bindings->output == NV_OUTPUT_COPY;
   if (bindings->clean_output == NV_OUTPUT_COPY) {
      nv_rect rect;
      int rc = full_copy_rect(&bindings->target, &rect);
      if (rc) {
         return rc;
      }
      regions[(*count)++] = (nv_copy_region){
          .src = &bindings->target,
          .dst = &bindings->clean_presentation,
          .rect = rect,
      };
   }
   if (copy_display) {
      const nv_image_view* source = bindings->display.size ? &bindings->display : &bindings->target;
      nv_rect rect;
      int rc = full_copy_rect(source, &rect);
      if (rc) {
         return rc;
      }
      regions[(*count)++] = (nv_copy_region){
          .src = source,
          .dst = &bindings->presentation,
          .rect = rect,
      };
   }
   return 0;
}

static int nvdec_submit_impl(nv_decoder* dec, const nv_cmd_writer* writer, const nv_bindings* bindings, nv_job* job,
                             uint64_t clear_address, uint64_t clear_bytes, const nv_fence* clear_wait) {
   uint32_t value = dec->sequence + 1;
   bool needs_copy = bindings->output == NV_OUTPUT_COPY || bindings->clean_output == NV_OUTPUT_COPY;
   bool needs_clear = clear_bytes != 0;
   nv_copy_region regions[2];
   unsigned region_count = 0;
   if (needs_copy) {
      if (!dec->copy) {
         return -ENOTSUP;
      }
      int rc = build_copy_regions(bindings, regions, &region_count);
      if (rc) {
         return rc;
      }
   }
   if (needs_clear) {
      if (!dec->copy) {
         return -ENOTSUP;
      }
      if (!job->aux_clear_reservation.active || (clear_address >> 40) || clear_bytes > (1ull << 40) - clear_address ||
          (clear_wait && !nv_fence_valid(clear_wait))) {
         return -EINVAL;
      }
   }

   nv_fence clear_done = {0};
   int rc = 0;
   uint32_t queued_words[512];
   nv_cmd_writer combined = {0};
   const nv_cmd_writer* submit_writer = writer;
   if (needs_clear) {
      rc = nv_fence_assign(&clear_done, dec->done, NVDEC_CLEARED, value);
      uint64_t clear_done_address = 0;
      if (!rc) {
         rc = nv_fence_address(&clear_done, &clear_done_address);
      }
      if (rc) {
         nv_fence_clear(&clear_done);
         return rc;
      }
      channel_writer_init(&combined, queued_words, sizeof queued_words / sizeof *queued_words);
      rc = channel_encode_semaphore(dec->channel, &combined, 0, dec->channel->ops->host_semaphore, NV_SEM_ACQUIRE, clear_done_address, value);
      if (!rc && (writer->count > combined.capacity - combined.count)) {
         rc = -ENOSPC;
      }
      if (!rc) {
         memcpy(&combined.words[combined.count], writer->words, writer->count * sizeof *writer->words);
         combined.count += writer->count;
         submit_writer = &combined;
      }
      if (rc) {
         nv_fence_clear(&clear_done);
         return rc;
      }
   }

   if (job->channel_reservation_count && job->channel_reservations[0].active) {
      rc = channel_submit_reserved_with_release(dec->channel, &job->channel_reservations[0], submit_writer->words, submit_writer->count,
                                                NVDEC_SUBCHANNEL, NV_SEM_METHOD_VIDEO, dec->done, NVDEC_DECODED, value);
   } else {
      rc = channel_submit_with_release(dec->channel, submit_writer->words, submit_writer->count, NVDEC_SUBCHANNEL, NV_SEM_METHOD_VIDEO, dec->done,
                                       NVDEC_DECODED, value);
   }
   if (rc) {
      /* Nothing was queued; keep the channel for a later frame. */
      nv_fence_clear(&clear_done);
      return rc;
   }
   dec->sequence = value;
   job->gpu_queued = true;

   nv_fence decoded = {0}, copy_done = {0}, final = {0};
   rc = nv_fence_assign(&decoded, dec->done, NVDEC_DECODED, value);
   bool copy_queued = false;
   if (rc) {
      nv_job_cancel_channel_reservations(job);
      nv_channel* queued[] = {dec->channel};
      nv_decoder_cancel(dec, queued, 1);
      nv_fence_clear(&clear_done);
      return rc;
   }
   if (needs_clear) {
      rc = nv_copy_memset_reserved(dec->copy, clear_address, clear_bytes, clear_wait, &clear_done, &job->aux_clear_reservation);
      if (!rc) {
         copy_queued = true;
      }
   }
   if (needs_copy) {
      if (!rc) {
         rc = nv_fence_assign(&copy_done, dec->done, NVDEC_COPIED, value);
      }
      if (!rc) {
         if (job->copy_reservation.active) {
            rc = nv_copy_submit_reserved(dec->copy, regions, region_count, &decoded, &copy_done, &job->copy_reservation);
         } else {
            rc = nv_copy_submit(dec->copy, regions, region_count, &decoded, &copy_done);
         }
      }
      if (!rc) {
         copy_queued = true;
         rc = nv_fence_copy(&final, &copy_done);
      }
   } else if (!rc) {
      rc = nv_fence_copy(&final, &decoded);
   }
   if (!rc) {
      rc = nv_fence_copy(&job->decode_fence, &decoded);
   }
   if (!rc) {
      rc = nv_fence_copy(&job->completion, &final);
   }
   if (!rc) {
      if (job->target_count > 1) {
         const nv_fence* clean = bindings->clean_output == NV_OUTPUT_COPY ? &copy_done : &decoded;
         const nv_fence* display = bindings->output == NV_OUTPUT_COPY ? &copy_done : &decoded;
         rc = nv_fence_copy(&job->target_fences[0], clean);
         if (!rc) {
            rc = nv_fence_copy(&job->target_fences[1], display);
         }
      } else {
         const nv_fence* display = bindings->output == NV_OUTPUT_COPY ? &copy_done : &decoded;
         rc = nv_fence_copy(&job->target_fences[0], display);
      }
   }
   nv_fence_clear(&decoded);
   nv_fence_clear(&copy_done);
   nv_fence_clear(&final);
   nv_fence_clear(&clear_done);
   if (rc) {
      nv_job_cancel_channel_reservations(job);
      int copy_rc = 0;
      if (copy_queued) {
         copy_rc = nv_copy_cancel(dec->copy);
      }
      nv_channel* queued[] = {dec->channel};
      nv_decoder_cancel(dec, queued, 1);
      if (copy_rc) {
         dec->quarantined = true;
      }
   }
   return rc;
}

int nvdec_submit(nv_decoder* dec, const nv_cmd_writer* writer, const nv_bindings* bindings, nv_job* job) {
   return nvdec_submit_impl(dec, writer, bindings, job, 0, 0, NULL);
}

int nvdec_submit_with_clear(nv_decoder* dec, const nv_cmd_writer* writer, const nv_bindings* bindings, nv_job* job,
                            uint64_t clear_address, uint64_t clear_bytes, const nv_fence* clear_wait) {
   if (!clear_bytes) {
      return nvdec_submit_impl(dec, writer, bindings, job, 0, 0, NULL);
   }
   return nvdec_submit_impl(dec, writer, bindings, job, clear_address, clear_bytes, clear_wait);
}
