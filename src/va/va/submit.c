#include "submit.h"

#include <errno.h>

#include "driver.h"
#include "log.h"
#include "quarantine.h"
#include "video/submit.h"

/* Preserve reference slots for the backend, but lock each surface once. */
static unsigned lock_picture(const nv_picture* pic, nv_surface** locked) {
   unsigned count = 0;
   for (unsigned i = 0; i < NV_MAX_REFERENCES + 2; ++i) {
      nv_surface* surface = i < NV_MAX_REFERENCES ? pic->refs[i] : i == NV_MAX_REFERENCES ? pic->target : pic->display_target;
      if (!surface) {
         continue;
      }
      unsigned j = 0;
      while (j < count && (uintptr_t)locked[j] < (uintptr_t)surface) {
         ++j;
      }
      if (j < count && locked[j] == surface) {
         continue;
      }
      for (unsigned k = count++; k > j; --k) {
         locked[k] = locked[k - 1];
      }
      locked[j] = surface;
   }
   for (unsigned i = 0; i < count; ++i) {
      pthread_mutex_lock(&locked[i]->lock);
   }
   return count;
}

VAStatus nv_va_submit_picture(nv_va_context* ctx, const nv_picture* pic) {
   nv_decoder* dec = &ctx->decoder;
   nv_surface* outputs[] = {pic->target, pic->display_target};
   const nv_decode_codec_caps* caps = &ctx->drv->profiles.hardware.codecs[ctx->config.desc.codec];
   if (pic->coded.width > caps->max_width || pic->coded.height > caps->max_height) {
      return VA_STATUS_ERROR_RESOLUTION_NOT_SUPPORTED;
   }
   if (dec->failed) {
      return VA_STATUS_ERROR_DECODING_ERROR;
   }
   if (!pic->target || pic->display_target == pic->target) {
      return VA_STATUS_ERROR_INVALID_SURFACE;
   }
   nv_surface* locked[NV_MAX_REFERENCES + 2];
   unsigned count = lock_picture(pic, locked);
   VAStatus status = VA_STATUS_SUCCESS;
   for (unsigned i = 0; i < 2 && outputs[i]; ++i) {
      const nv_surface* target = outputs[i];
      if (target->width < pic->coded.width || target->height < pic->coded.height ||
          (pic->part == NV_SECOND_FIELD && (!target->first_field || target->writer_id != ctx->id || target->writer_sequence != dec->sequence ||
                                            nv_surface_decode_failed(target) || target->coded_width != pic->coded.width || target->coded_height != pic->coded.height))) {
         status = VA_STATUS_ERROR_INVALID_SURFACE;
         goto done;
      }
   }
   for (unsigned i = 0; i < NV_MAX_REFERENCES; ++i) {
      const nv_surface* ref = pic->refs[i];
      if (ref && (ref == pic->target || ref == pic->display_target || !ref->decode || ref->first_field || nv_surface_decode_failed(ref) || ref->writer_id != ctx->id ||
                  ref->coded_width != pic->coded.width || ref->coded_height != pic->coded.height)) {
         status = VA_STATUS_ERROR_INVALID_SURFACE;
         goto done;
      }
   }

   nv_bindings bindings;
   nv_picture_update update;
   int rc = nv_prepare_picture_locked(&ctx->drv->presentation, dec, pic, &bindings, &update);
   if (rc) {
      NV_LOG(NV_LOG_ERROR, "prepare %s: %s (%d)", dec->ops->name, rm_error_string(rc), rc);
      status = rc == -ENOTSUP ? VA_STATUS_ERROR_UNIMPLEMENTED : rc == -EINVAL ? VA_STATUS_ERROR_INVALID_SURFACE : VA_STATUS_ERROR_ALLOCATION_FAILED;
      goto done;
   }
   rc = nv_decoder_start(dec);
   if (rc) {
      nv_finish_picture_locked(&update, false);
      NV_LOG(NV_LOG_ERROR, "open %s: %s (%d)", dec->ops->name, rm_error_string(rc), rc);
      status = VA_STATUS_ERROR_OPERATION_FAILED;
      goto done;
   }

   uint32_t sequence = dec->sequence;
   rc = dec->ops->decode(dec, pic, &bindings);
   if (dec->quarantined) {
      /* RM could not prove the failed channels stopped. Keep every storage
       * this job could touch alive until RM client teardown. */
      if (nv_quarantine_add(ctx->drv, pic, &update.target, &update.display_target, &dec->guard)) {
         dec->quarantined = false;
      }
   }
   nv_finish_picture_locked(&update, !rc);
   if (rc) {
      NV_LOG(NV_LOG_ERROR, "decode %s: %s (%d)", dec->ops->name, rm_error_string(rc), rc);
      status = VA_STATUS_ERROR_DECODING_ERROR;
   } else {
      dec->coded = pic->coded;
   }
   /* Firmware can report a bad picture after the engine completed.
    * A reused target may already have been overwritten in that case. */
   if (!rc || dec->failed || dec->sequence != sequence) {
      for (unsigned i = 0; i < 2 && outputs[i]; ++i) {
         nv_surface* target = outputs[i];
         target->writer_id = ctx->id;
         target->writer_sequence = dec->sequence;
         target->first_field = pic->part == NV_FIRST_FIELD;
         target->coded_width = pic->coded.width;
         target->coded_height = pic->coded.height;
         if (rc) {
            target->error = (nv_surface_error){
                .type = rc == -EIO ? NV_DECODE_ERROR_MB : NV_DECODE_ERROR_RESET,
            };
         } else {
            target->error = (nv_surface_error){0};
         }
         if (nv_fence_valid(&dec->completion)) {
            if (nv_fence_copy(&target->last_write, &dec->completion)) {
               nv_fence_clear(&target->last_write);
            }
         }
         ++target->generation;
      }
   }
done:
   while (count) {
      pthread_mutex_unlock(&locked[--count]->lock);
   }
   return status;
}
