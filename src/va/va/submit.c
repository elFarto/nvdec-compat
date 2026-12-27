#include "submit.h"

#include <errno.h>
#include <stdlib.h>

#include "driver.h"
#include "log.h"
#include "quarantine.h"
#include "video/input.h"
#include "video/job.h"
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

static unsigned lock_outputs(nv_surface* const* outputs, unsigned count, nv_surface** locked) {
   unsigned locked_count = 0;
   for (unsigned i = 0; i < count; ++i) {
      nv_surface* surface = outputs[i];
      if (!surface) {
         continue;
      }
      unsigned j = 0;
      while (j < locked_count && (uintptr_t)locked[j] < (uintptr_t)surface) {
         ++j;
      }
      if (j < locked_count && locked[j] == surface) {
         continue;
      }
      for (unsigned k = locked_count++; k > j; --k) {
         locked[k] = locked[k - 1];
      }
      locked[j] = surface;
   }
   for (unsigned i = 0; i < locked_count; ++i) {
      pthread_mutex_lock(&locked[i]->lock);
   }
   return locked_count;
}

static void quarantine_job_input(nv_job* job, nv_decoder* dec) {
   if (job->input && dec->quarantined) {
      if (!dec->guard.dev) {
         dec->guard.dev = dec->dev;
      }
      nv_decoder_input_detach(job->input, &dec->guard.gpu, &dec->guard.cpu, &dec->guard.memory);
      job->input = NULL;
   }
}

static int job_retire_callback(nv_job* job) {
   nv_va_context* ctx = job->ctx;
   if (!ctx || !ctx->decoder.ops || !ctx->decoder.ops->retire) {
      return 0;
   }
   return ctx->decoder.ops->retire(&ctx->decoder, job);
}

static int pin_job(nv_job* job, const nv_picture* pic, const nv_picture_update* update) {
   if (pic->target) {
      surface_ref(pic->target);
      job->targets[job->target_count++] = pic->target;
   }
   if (pic->display_target) {
      surface_ref(pic->display_target);
      job->targets[job->target_count++] = pic->display_target;
   }
   for (unsigned i = 0; i < NV_MAX_REFERENCES; ++i) {
      if (pic->refs[i]) {
         surface_ref(pic->refs[i]);
         job->references[i] = pic->refs[i];
         job->ref_generations[i] = pic->refs[i]->generation;
      }
   }
   const nv_surface_update* updates[] = {&update->target, &update->display_target};
   for (unsigned i = 0; i < 2; ++i) {
      if (!updates[i]->surface) {
         continue;
      }
      nv_surface_storage* slots[] = {updates[i]->decode, updates[i]->display, updates[i]->presentation};
      for (unsigned j = 0; j < 3; ++j) {
         if (slots[j] && nv_job_add_storage(job, slots[j])) {
            return -ENOSPC;
         }
      }
   }
   for (unsigned i = 0; i < NV_MAX_REFERENCES; ++i) {
      if (pic->refs[i] && pic->refs[i]->decode && nv_job_add_storage(job, pic->refs[i]->decode)) {
         return -ENOSPC;
      }
   }
   return 0;
}

static int add_pending_dependency(nv_job* job, uint64_t dependency_id) {
   if (!dependency_id) {
      return 0;
   }
   nv_job* dependency = nv_job_registry_get(&job->drv->jobs, dependency_id);
   if (!dependency) {
      return -EINVAL;
   }
   int rc = nv_job_add_dependency(job, dependency);
   nv_job_unref(dependency);
   return rc;
}

static int add_pending_dependencies(nv_job* job, const nv_picture* pic) {
   for (unsigned i = 0; i < NV_MAX_REFERENCES; ++i) {
      if (pic->refs[i] && pic->refs[i]->pending_job) {
         int rc = add_pending_dependency(job, pic->refs[i]->pending_job);
         if (rc) {
            return rc;
         }
      }
   }
   if (pic->part == NV_SECOND_FIELD && pic->target && pic->target->pending_job) {
      int rc = add_pending_dependency(job, pic->target->pending_job);
      if (rc) {
         return rc;
      }
   }
   return 0;
}

static void publish_pending(nv_job* job, nv_va_context* ctx, const nv_picture* pic) {
   for (unsigned i = 0; i < job->target_count; ++i) {
      nv_surface* target = job->targets[i];
      target->writer_id = ctx->id;
      target->writer_sequence = ctx->decoder.sequence;
      target->first_field = pic->part == NV_FIRST_FIELD;
      target->coded_width = pic->coded.width;
      target->coded_height = pic->coded.height;
      target->error = (nv_surface_error){0};
      target->content = NV_CONTENT_PENDING;
      target->pending_job = job->id;
      target->generation = job->target_generations[i];
      const nv_fence* decode_fence = nv_fence_valid(&job->decode_fence) ? &job->decode_fence : nv_job_target_fence(job, i);
      const nv_fence* output_fence = nv_job_target_fence(job, i);
      surface_set_write_fences(target, decode_fence, decode_fence, output_fence);
   }
}

static void publish_result(nv_job* job, int rc) {
   nv_surface* outputs[NV_JOB_MAX_TARGETS] = {0};
   for (unsigned i = 0; i < job->target_count; ++i) {
      outputs[i] = job->targets[i];
   }
   nv_surface* locked[NV_JOB_MAX_TARGETS];
   unsigned count = lock_outputs(outputs, job->target_count, locked);
   for (unsigned i = 0; i < job->target_count; ++i) {
      nv_surface* target = job->targets[i];
      if (target->generation != job->target_generations[i]) {
         continue;
      }
      target->pending_job = 0;
      if (rc) {
         target->content = NV_CONTENT_FAILED;
         target->error = (nv_surface_error){
             .type = rc == -EIO ? NV_DECODE_ERROR_MB : NV_DECODE_ERROR_RESET,
         };
      } else {
         target->content = NV_CONTENT_READY;
         target->error = (nv_surface_error){0};
      }
   }
   while (count) {
      pthread_mutex_unlock(&locked[--count]->lock);
   }
}

static int wait_job(nv_job* job) {
   if (!nv_fence_valid(&job->completion)) {
      return 0;
   }
   return nv_fence_wait(&job->completion, 2000);
}

static int fail_queued_job(nv_job* job, int result) {
   nv_va_context* ctx = job->ctx;
   nv_decoder* dec = ctx ? &ctx->decoder : NULL;
   if (dec) {
      bool copy_failed = false;
      if (dec->copy) {
         int copy_rc = nv_copy_cancel(dec->copy);
         if (copy_rc) {
            copy_failed = true;
         }
      }
      nv_channel* queued[] = {dec->channel, dec->reconstruct, dec->present};
      nv_decoder_cancel(dec, queued, 3);
      if (copy_failed) {
         dec->quarantined = true;
      }
      quarantine_job_input(job, dec);
      if (dec->quarantined && job->drv) {
         if (nv_quarantine_add_job(job->drv, job, &dec->guard)) {
            dec->quarantined = false;
         }
      }
   }
   job->result = result;
   job->state = NV_JOB_FAILED;
   publish_result(job, result);
   nv_job_release_dependencies(job);
   if (ctx) {
      nv_decoder_state_tail_clear(&ctx->decoder, job);
   }
   if (job->drv) {
      nv_job_registry_remove(&job->drv->jobs, job);
   }
   return result;
}

static int retire_job_locked(nv_job* job) {
   if (!job) {
      return 0;
   }
   if (job->state != NV_JOB_QUEUED) {
      if (job->ctx) {
         nv_decoder_state_tail_clear(&job->ctx->decoder, job);
      }
      if (job->drv) {
         nv_job_registry_remove(&job->drv->jobs, job);
      }
      return job->result;
   }
   int result = 0;
   for (unsigned i = 0; i < job->dependency_count; ++i) {
      int dep_result = retire_job_locked(job->dependencies[i]);
      if (dep_result && !result) {
         result = dep_result;
      }
   }
   int wait_rc = wait_job(job);
   if (wait_rc) {
      int fail_result = result ? result : (wait_rc == -ETIMEDOUT ? -ETIMEDOUT : -EIO);
      return fail_queued_job(job, fail_result);
   }
   if (!result) {
      result = job->retire ? job->retire(job) : 0;
   }
   job->result = result;
   job->state = result ? NV_JOB_FAILED : NV_JOB_RETIRED;
   publish_result(job, result);
   if (!result && job->ctx) {
      job->ctx->decoder.coded = job->coded;
   }
   nv_job_release_dependencies(job);
   if (job->ctx) {
      nv_decoder_state_tail_clear(&job->ctx->decoder, job);
   }
   if (job->drv) {
      nv_job_registry_remove(&job->drv->jobs, job);
   }
   return result;
}

static nv_job* registry_find_context_job(nv_driver* drv, nv_va_context* ctx) {
   nv_job* found = NULL;
   pthread_mutex_lock(&drv->jobs.lock);
   for (nv_job* job = drv->jobs.head; job; job = job->next) {
      if (job->ctx == ctx) {
         nv_job_ref(job);
         found = job;
         break;
      }
   }
   pthread_mutex_unlock(&drv->jobs.lock);
   return found;
}

void nv_va_drain_context_jobs(nv_driver* drv, nv_va_context* ctx) {
   if (!drv || !ctx) {
      return;
   }
   for (;;) {
      nv_job* job = registry_find_context_job(drv, ctx);
      if (!job) {
         return;
      }
      pthread_mutex_lock(&ctx->lock);
      if (job->state == NV_JOB_QUEUED) {
         (void)retire_job_locked(job);
      } else if (job->drv) {
         nv_job_registry_remove(&job->drv->jobs, job);
      }
      pthread_mutex_unlock(&ctx->lock);
      nv_job_unref(job);
   }
}

void nv_va_drain_all_jobs(nv_driver* drv) {
   if (!drv) {
      return;
   }
   for (;;) {
      nv_job* job = NULL;
      pthread_mutex_lock(&drv->jobs.lock);
      if (drv->jobs.head) {
         job = drv->jobs.head;
         nv_job_ref(job);
      }
      pthread_mutex_unlock(&drv->jobs.lock);
      if (!job) {
         return;
      }
      nv_va_context* ctx = job->ctx;
      if (ctx) {
         pthread_mutex_lock(&ctx->lock);
         if (job->state == NV_JOB_QUEUED) {
            (void)retire_job_locked(job);
         } else if (job->drv) {
            nv_job_registry_remove(&job->drv->jobs, job);
         }
         pthread_mutex_unlock(&ctx->lock);
      } else if (job->drv) {
         nv_job_registry_remove(&job->drv->jobs, job);
      }
      nv_job_unref(job);
   }
}

int nv_va_retire_job(nv_driver* drv, uint64_t job_id) {
   if (!drv || !job_id) {
      return 0;
   }
   nv_job* job = nv_job_registry_get(&drv->jobs, job_id);
   if (!job) {
      return 0;
   }
   nv_va_context* ctx = job->ctx;
   int result = job->result;
   if (ctx) {
      pthread_mutex_lock(&ctx->lock);
      result = retire_job_locked(job);
      pthread_mutex_unlock(&ctx->lock);
   } else {
      nv_job_registry_remove(&drv->jobs, job);
   }
   nv_job_unref(job);
   return result;
}

static VAStatus validate_picture_locked(nv_va_context* ctx, nv_decoder* dec, const nv_picture* pic, nv_surface* const* outputs) {
   for (unsigned i = 0; i < 2 && outputs[i]; ++i) {
      const nv_surface* target = outputs[i];
      if (target->width < pic->coded.width || target->height < pic->coded.height ||
          (pic->part == NV_SECOND_FIELD && (!target->first_field || target->writer_id != ctx->id || target->writer_sequence != dec->sequence ||
                                            nv_surface_decode_failed(target) || target->coded_width != pic->coded.width || target->coded_height != pic->coded.height))) {
         return VA_STATUS_ERROR_INVALID_SURFACE;
      }
   }
   for (unsigned i = 0; i < NV_MAX_REFERENCES; ++i) {
      const nv_surface* ref = pic->refs[i];
      if (ref && (ref == pic->target || ref == pic->display_target || !ref->decode || ref->first_field || nv_surface_decode_failed(ref) || ref->writer_id != ctx->id ||
                  ref->coded_width != pic->coded.width || ref->coded_height != pic->coded.height)) {
         return VA_STATUS_ERROR_INVALID_SURFACE;
      }
   }
   return VA_STATUS_SUCCESS;
}

static int reserve_decoder_channels(nv_decoder* dec, nv_job* job) {
   nv_channel* channels[3];
   unsigned count = 0;
   if (dec->reconstruct || dec->present) {
      if (dec->channel) {
         channels[count++] = dec->channel;
      }
      if (dec->reconstruct) {
         channels[count++] = dec->reconstruct;
      }
      if (dec->present) {
         channels[count++] = dec->present;
      }
   } else if (dec->channel) {
      channels[count++] = dec->channel;
   }
   for (unsigned i = 0; i < count; ++i) {
      int rc = channel_reserve_wait(channels[i], &job->channel_reservations[i], 2000);
      if (rc) {
         for (unsigned j = 0; j < i; ++j) {
            channel_reservation_cancel(&job->channel_reservations[j]);
         }
         return rc;
      }
      job->channel_reservation_count = i + 1;
   }
   return 0;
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
   VAStatus status = validate_picture_locked(ctx, dec, pic, outputs);
   while (count) {
      pthread_mutex_unlock(&locked[--count]->lock);
   }
   if (status != VA_STATUS_SUCCESS) {
      return status;
   }

   nv_job* job = nv_job_create();
   if (!job) {
      return VA_STATUS_ERROR_ALLOCATION_FAILED;
   }
   job->drv = ctx->drv;
   job->ctx = ctx;
   job->retire = job_retire_callback;
   job->context_unref = nv_va_context_unref;
   job->coded = pic->coded;
   nv_va_context_ref(ctx);
   int rc = nv_decoder_start(dec);
   if (rc) {
      NV_LOG(NV_LOG_ERROR, "open %s: %s (%d)", dec->ops->name, rm_error_string(rc), rc);
      nv_job_unref(job);
      return VA_STATUS_ERROR_OPERATION_FAILED;
   }
   rc = reserve_decoder_channels(dec, job);
   if (rc) {
      status = rc == -ETIMEDOUT ? VA_STATUS_ERROR_TIMEDOUT : VA_STATUS_ERROR_OPERATION_FAILED;
      nv_job_unref(job);
      return status;
   }

   count = 0;
   nv_bindings bindings;
   nv_picture_update update;
   bool update_staged = false;

   for (;;) {
      count = lock_picture(pic, locked);
      status = validate_picture_locked(ctx, dec, pic, outputs);
      if (status != VA_STATUS_SUCCESS) {
         goto done;
      }

      rc = nv_prepare_picture_locked(&ctx->drv->presentation, dec, pic, &bindings, &update);
      if (rc) {
         NV_LOG(NV_LOG_ERROR, "prepare %s: %s (%d)", dec->ops->name, rm_error_string(rc), rc);
         status = rc == -ENOTSUP ? VA_STATUS_ERROR_UNIMPLEMENTED : rc == -EINVAL ? VA_STATUS_ERROR_INVALID_SURFACE : VA_STATUS_ERROR_ALLOCATION_FAILED;
         goto done;
      }
      update_staged = true;

      bool needs_output_copy = bindings.output == NV_OUTPUT_COPY || bindings.clean_output == NV_OUTPUT_COPY;
      bool needs_aux_clear = dec->ops->needs_aux_clear && dec->ops->needs_aux_clear(dec, pic);
      if (!needs_output_copy && job->copy_reservation.active) {
         channel_reservation_cancel(&job->copy_reservation);
      }
      if (!needs_aux_clear && job->aux_clear_reservation.active) {
         channel_reservation_cancel(&job->aux_clear_reservation);
      }
      if (needs_aux_clear && !job->aux_clear_reservation.active) {
         if (!dec->copy) {
            status = VA_STATUS_ERROR_UNIMPLEMENTED;
            goto done;
         }
         rc = nv_copy_context_reserve(dec->copy, &job->aux_clear_reservation);
         if (rc == -EAGAIN) {
            nv_finish_picture_locked(&update, false);
            update_staged = false;
            while (count) {
               pthread_mutex_unlock(&locked[--count]->lock);
            }
            rc = nv_copy_context_reserve_wait(dec->copy, &job->aux_clear_reservation, 2000);
            if (rc) {
               status = rc == -ETIMEDOUT ? VA_STATUS_ERROR_TIMEDOUT : VA_STATUS_ERROR_OPERATION_FAILED;
               goto done;
            }
            continue;
         }
         if (rc) {
            status = rc == -ENOTSUP ? VA_STATUS_ERROR_UNIMPLEMENTED : VA_STATUS_ERROR_OPERATION_FAILED;
            goto done;
         }
      }
      if (needs_output_copy && !job->copy_reservation.active) {
         if (!dec->copy) {
            status = VA_STATUS_ERROR_UNIMPLEMENTED;
            goto done;
         }
         rc = nv_copy_context_reserve(dec->copy, &job->copy_reservation);
         if (rc == -EAGAIN) {
            nv_finish_picture_locked(&update, false);
            update_staged = false;
            while (count) {
               pthread_mutex_unlock(&locked[--count]->lock);
            }
            rc = nv_copy_context_reserve_wait(dec->copy, &job->copy_reservation, 2000);
            if (rc) {
               status = rc == -ETIMEDOUT ? VA_STATUS_ERROR_TIMEDOUT : VA_STATUS_ERROR_OPERATION_FAILED;
               goto done;
            }
            continue;
         }
         if (rc) {
            status = rc == -ENOTSUP ? VA_STATUS_ERROR_UNIMPLEMENTED : VA_STATUS_ERROR_OPERATION_FAILED;
            goto done;
         }
      }
      break;
   }

   for (unsigned i = 0; i < 2 && outputs[i]; ++i) {
      job->target_generations[i] = outputs[i]->generation + 1;
   }
   if (pin_job(job, pic, &update)) {
      status = VA_STATUS_ERROR_ALLOCATION_FAILED;
      goto done;
   }
   if (add_pending_dependencies(job, pic)) {
      status = VA_STATUS_ERROR_INVALID_SURFACE;
      goto done;
   }

   uint32_t sequence = dec->sequence;
   rc = dec->ops->decode(dec, pic, &bindings, job);
   if (rc) {
      quarantine_job_input(job, dec);
      if (dec->quarantined) {
         if (nv_quarantine_add(ctx->drv, pic, &update.target, &update.display_target, &dec->guard)) {
            dec->quarantined = false;
         }
      }
      bool committed = job->gpu_queued || dec->failed || dec->sequence != sequence;
      nv_finish_picture_locked(&update, false);
      update_staged = false;
      if (committed) {
         for (unsigned i = 0; i < 2 && outputs[i]; ++i) {
            nv_surface* target = outputs[i];
            target->writer_id = ctx->id;
            target->writer_sequence = dec->sequence;
            target->first_field = pic->part == NV_FIRST_FIELD;
            target->coded_width = pic->coded.width;
            target->coded_height = pic->coded.height;
            target->content = NV_CONTENT_FAILED;
            target->error = (nv_surface_error){.type = rc == -EIO ? NV_DECODE_ERROR_MB : NV_DECODE_ERROR_RESET};
            target->pending_job = 0;
            ++target->generation;
         }
      }
      NV_LOG(NV_LOG_ERROR, "decode %s: %s (%d)", dec->ops->name, rm_error_string(rc), rc);
      status = VA_STATUS_ERROR_DECODING_ERROR;
      goto done;
   }
   job->gpu_queued = true;
   job->state = NV_JOB_QUEUED;
   if (!nv_job_registry_add(&ctx->drv->jobs, job)) {
      nv_channel* queued[] = {dec->channel, dec->reconstruct, dec->present};
      nv_decoder_cancel(dec, queued, 3);
      status = VA_STATUS_ERROR_OPERATION_FAILED;
      goto done;
   }

   nv_finish_picture_locked(&update, true);
   update_staged = false;
   publish_pending(job, ctx, pic);

   while (count) {
      pthread_mutex_unlock(&locked[--count]->lock);
   }
   count = 0;

   if (dec->ops->async_safe) {
      nv_job_unref(job);
      job = NULL;
      status = VA_STATUS_SUCCESS;
      goto done;
   }

   /* Synchronous compatibility for backends that still need the host wait. */
   int wait_rc = wait_job(job);
   int result = 0;
   if (wait_rc) {
      bool copy_failed = false;
      if (dec->copy) {
         int copy_rc = nv_copy_cancel(dec->copy);
         if (copy_rc) {
            copy_failed = true;
         }
      }
      nv_channel* queued[] = {dec->channel, dec->reconstruct, dec->present};
      nv_decoder_cancel(dec, queued, 3);
      if (copy_failed) {
         dec->quarantined = true;
      }
      quarantine_job_input(job, dec);
      if (dec->quarantined) {
         if (nv_quarantine_add(ctx->drv, pic, &update.target, &update.display_target, &dec->guard)) {
            dec->quarantined = false;
         }
      }
      result = wait_rc == -ETIMEDOUT ? -ETIMEDOUT : -EIO;
      job->state = NV_JOB_FAILED;
      job->result = result;
      publish_result(job, result);
      nv_decoder_state_tail_clear(dec, job);
      nv_job_registry_remove(&ctx->drv->jobs, job);
      nv_job_unref(job);
      job = NULL;
      status = VA_STATUS_ERROR_DECODING_ERROR;
      goto done;
   }

   result = job->retire ? job->retire(job) : 0;
   job->result = result;
   job->state = result ? NV_JOB_FAILED : NV_JOB_RETIRED;
   publish_result(job, result);
   if (!result) {
      dec->coded = job->coded;
   }
   nv_decoder_state_tail_clear(dec, job);
   nv_job_registry_remove(&ctx->drv->jobs, job);
   nv_job_unref(job);
   job = NULL;
   if (result) {
      NV_LOG(NV_LOG_ERROR, "retire %s: %s (%d)", dec->ops->name, rm_error_string(result), result);
      status = VA_STATUS_ERROR_DECODING_ERROR;
   }
done:
   if (update_staged) {
      nv_finish_picture_locked(&update, false);
   }
   if (job) {
      nv_decoder_state_tail_clear(dec, job);
      nv_job_cancel_channel_reservations(job);
      nv_job_unref(job);
   }
   while (count) {
      pthread_mutex_unlock(&locked[--count]->lock);
   }
   return status;
}
