#include "av1_nvdec.h"

#include <drm_fourcc.h>
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include <classes/video/clc9b0.h>

#include "av1_cdf.h"
#include "drm/layout.h"
#include "layout.h"
#include "nvdec.h"
#include "video/av1.h"

enum {
   UNIT = 256,
   AV1_APPLICATION = 0x12,
   SETUP_BYTES = 0x5000,
   TILE_OFFSET = 0x300,
   GLOBAL_MODEL_OFFSET = 0x1300,
   FILM_GRAIN_OFFSET = 0x1400,
   STATUS_OFFSET = 0x4700,
   FILTER_WIDTH_STRIDE = 0x500,
   MAX_FRAME_DISTANCE = 31,
   STATE_SLOTS = 32,
   GPTIMER_CYCLES = 0x04d3f640,
};

_Static_assert(FILM_GRAIN_OFFSET + sizeof(AV1FilmGrainMemory) == STATUS_OFFSET, "AV1 film grain scratch");

typedef struct av1_aux_layout {
   unsigned width, height;
   uint64_t mv_size, seg_size;
   uint64_t states_cdf, states_mv, states_seg;
   uint64_t total;
} av1_aux_layout;

typedef struct av1_scratch_layout {
   uint64_t filter, filter_size;
   uint64_t filter_vert, cdef_vert, hus_vert, lr_vert, fgs_vert;
   uint64_t filter_unknown;
   uint64_t intra_top, stream, stream_size;
   uint64_t cdf_read, cdf_write, dummy;
   uint64_t total;
} av1_scratch_layout;

typedef struct av1_state_entry {
   bool valid;
   bool intra;
   bool has_segment_map;
   uint32_t sequence;
   uint32_t last_used;
   uint16_t order_hint;
   uint16_t ref_hints[NV_AV1_REFS_PER_FRAME];
   uint16_t upscaled_width;
   unsigned coded_mi_cols;
} av1_state_entry;

typedef struct av1_det_state {
   av1_state_entry entries[STATE_SLOTS];
   bool layout_valid;
   unsigned width, height;
   uint64_t mv_size, seg_size;
   uint32_t use_counter;
} av1_det_state;

typedef struct av1_nvdec_job av1_nvdec_job;

typedef struct av1_state {
   av1_det_state det;
   rm_semaphore* done;
   pthread_t worker;
   pthread_mutex_t lock;
   pthread_cond_t cond;
   bool worker_started;
   atomic_bool worker_stop;
   av1_nvdec_job* queue_head;
   av1_nvdec_job* queue_tail;
   nv_job* stopped_job;
} av1_state;

static void* av1_worker_thread(void* arg);
static void av1_worker_join(nv_decoder* dec);

static uint64_t align_unit(uint64_t bytes) {
   return (bytes + UNIT - 1) & ~(uint64_t)(UNIT - 1);
}

static unsigned width_units(unsigned width) {
   return (width + 127) / 128 + 1;
}

static int av1_nvdec_open(nv_decoder* dec) {
   av1_state* state = calloc(1, sizeof *state);
   if (!state) {
      return -ENOMEM;
   }
   atomic_init(&state->worker_stop, false);
   int rc = pthread_mutex_init(&state->lock, NULL);
   if (rc) {
      free(state);
      return -rc;
   }
   rc = pthread_cond_init(&state->cond, NULL);
   if (rc) {
      pthread_mutex_destroy(&state->lock);
      free(state);
      return -rc;
   }
   rc = nvdec_open(dec, AV1_APPLICATION);
   if (rc) {
      pthread_cond_destroy(&state->cond);
      pthread_mutex_destroy(&state->lock);
      free(state);
      return rc;
   }
   dec->private_data = state;
   rc = rm_semaphore_ref(dec->done);
   if (!rc) {
      state->done = dec->done;
      rc = pthread_create(&state->worker, NULL, av1_worker_thread, state);
      if (!rc) {
         state->worker_started = true;
      } else {
         rm_semaphore_unref(state->done);
         state->done = NULL;
      }
   }
   if (rc) {
      dec->private_data = NULL;
      pthread_cond_destroy(&state->cond);
      pthread_mutex_destroy(&state->lock);
      free(state);
   }
   return rc;
}

static void av1_nvdec_close(nv_decoder* dec) {
   av1_state* state = dec->private_data;
   if (state) {
      av1_worker_join(dec);
      pthread_cond_destroy(&state->cond);
      pthread_mutex_destroy(&state->lock);
      free(state);
      dec->private_data = NULL;
   }
   nv_decoder_release(dec);
}

static int av1_nvdec_plan(const nv_decoder* dec, const nv_picture* picture, const nv_surface_alloc* dst,
                          const nv_surface_alloc* display_dst, nv_decode_plan* out) {
   const nv_picture_av1* pic = (const nv_picture_av1*)picture;
   uint32_t fourcc = nv_fourcc_for_420_depth(pic->bit_depth);
   if (pic->grain.apply_grain) {
      if (display_dst && !nv_layout_same_geometry(&dst->layout, &display_dst->layout)) {
         return -ENOTSUP;
      }
      return nvdec_plan_display(dec, picture, dst, display_dst, fourcc, out);
   }
   return nvdec_plan_semiplanar(dec, picture, dst, display_dst, fourcc, out);
}

static void aux_layout_build(av1_aux_layout* l, unsigned width, unsigned height) {
   memset(l, 0, sizeof *l);
   l->width = width;
   l->height = height;
   l->mv_size = AV1_TEMPORAL_MV_BUF_SIZE(width, height);
   l->seg_size = AV1_SEGMENT_ID_BUF_SIZE(width, height);
   l->states_cdf = 0;
   l->states_mv = align_unit((uint64_t)STATE_SLOTS * NV_AV1_CDF_BYTES);
   l->states_seg = align_unit(l->states_mv + (uint64_t)STATE_SLOTS * l->mv_size);
   l->total = align_unit(l->states_seg + (uint64_t)STATE_SLOTS * l->seg_size);
}

static uint64_t aux_cdf_offset(unsigned index) {
   return (uint64_t)index * NV_AV1_CDF_BYTES;
}

static uint64_t aux_mv_offset(const av1_aux_layout* l, unsigned index) {
   return l->states_mv + (uint64_t)index * l->mv_size;
}

static uint64_t aux_seg_offset(const av1_aux_layout* l, unsigned index) {
   return l->states_seg + (uint64_t)index * l->seg_size;
}

static void scratch_layout_build(av1_scratch_layout* l, const av1_aux_layout* aux, uint32_t stream_len) {
   memset(l, 0, sizeof *l);
   l->filter = SETUP_BYTES;
   l->filter_vert = AV1_DBLK_TOP_BUF_SIZE(aux->width);
   l->cdef_vert = l->filter_vert + AV1_DBLK_LEFT_BUF_SIZE(aux->height);
   l->hus_vert = l->cdef_vert + AV1_CDEF_LEFT_BUF_SIZE(aux->height);
   l->lr_vert = l->hus_vert + AV1_HUS_LEFT_BUF_SIZE(aux->height);
   l->fgs_vert = l->lr_vert + AV1_LR_LEFT_BUF_SIZE(aux->height);
   l->filter_size = l->fgs_vert + AV1_FGS_LEFT_BUF_SIZE(aux->height);
   l->filter_unknown = l->filter + l->filter_size;
   /* CUVID's width-scaled tail before the intra-top buffer. The same count
    * fills extended setup byte 0x244. */
   uint64_t tail = (uint64_t)FILTER_WIDTH_STRIDE * width_units(aux->width);
   uint64_t off = l->filter + l->filter_size + tail;
   l->intra_top = align_unit(off);
   off = l->intra_top + AV1_INTRA_TOP_BUF_SIZE;
   l->stream = align_unit(off);
   l->stream_size = align_unit(stream_len);
   off = l->stream + l->stream_size;
   l->cdf_read = align_unit(off);
   off = l->cdf_read + NV_AV1_CDF_BYTES;
   l->cdf_write = align_unit(off);
   off = l->cdf_write + NV_AV1_CDF_BYTES;
   l->dummy = align_unit(off);
   off = l->dummy + (aux->mv_size > aux->seg_size ? aux->mv_size : aux->seg_size);
   l->total = align_unit(off);
}

static av1_state_entry* state_find(av1_det_state* state, uint32_t sequence) {
   for (unsigned i = 0; i < STATE_SLOTS; ++i) {
      if (state->entries[i].valid && state->entries[i].sequence == sequence) {
         state->entries[i].last_used = ++state->use_counter;
         return &state->entries[i];
      }
   }
   return NULL;
}

static unsigned state_index(const av1_det_state* state, const av1_state_entry* entry) {
   return (unsigned)(entry - state->entries);
}

static const av1_det_state* av1_visible_det(const nv_decoder* dec) {
   if (!dec || !dec->private_data) {
      return NULL;
   }
   nv_job* tail = nv_decoder_state_tail(dec);
   const av1_state* state = dec->private_data;
   return tail && tail->next_state ? (const av1_det_state*)tail->next_state : &state->det;
}

static int relative_distance(unsigned a, unsigned b, unsigned bits) {
   if (!bits) {
      return 0;
   }
   unsigned modulus = 1u << bits;
   unsigned delta = (a - b) & (modulus - 1);
   return delta >= modulus / 2 ? (int)delta - (int)modulus : (int)delta;
}

static void skip_mode_frames(const nv_picture_av1* pic, const uint16_t hints[NV_AV1_REFS_PER_FRAME], nvdec_av1_pic_s* desc) {
   if (pic->frame_is_intra || !pic->setup.skip_mode_flag || !pic->setup.frame_reference_mode || !pic->enable_order_hint) {
      return;
   }
   unsigned bits = pic->order_hint_bits;
   int forward_idx = -1, backward_idx = -1, second_forward_idx = -1;
   unsigned forward_hint = 0, backward_hint = 0, second_forward_hint = 0;
   for (unsigned i = 0; i < NV_AV1_REFS_PER_FRAME; ++i) {
      unsigned ref_hint = hints[i];
      int dist = relative_distance(ref_hint, pic->order_hint, bits);
      if (dist < 0) {
         if (forward_idx < 0 || relative_distance(ref_hint, forward_hint, bits) > 0) {
            forward_idx = (int)i;
            forward_hint = ref_hint;
         }
      } else if (dist > 0) {
         if (backward_idx < 0 || relative_distance(ref_hint, backward_hint, bits) < 0) {
            backward_idx = (int)i;
            backward_hint = ref_hint;
         }
      }
   }
   if (forward_idx < 0) {
      return;
   }
   int first, second;
   if (backward_idx >= 0) {
      first = forward_idx < backward_idx ? forward_idx : backward_idx;
      second = forward_idx < backward_idx ? backward_idx : forward_idx;
   } else {
      for (unsigned i = 0; i < NV_AV1_REFS_PER_FRAME; ++i) {
         unsigned ref_hint = hints[i];
         if (relative_distance(ref_hint, forward_hint, bits) < 0) {
            if (second_forward_idx < 0 || relative_distance(ref_hint, second_forward_hint, bits) > 0) {
               second_forward_idx = (int)i;
               second_forward_hint = ref_hint;
            }
         }
      }
      if (second_forward_idx < 0) {
         return;
      }
      first = forward_idx < second_forward_idx ? forward_idx : second_forward_idx;
      second = forward_idx < second_forward_idx ? second_forward_idx : forward_idx;
   }
   desc->skip_ref0 = (uint8_t)(first + 1);
   desc->skip_ref1 = (uint8_t)(second + 1);
}

struct av1_nvdec_job {
   struct av1_nvdec_job* queued_next;
   nv_job* job;
   nv_fence wait_fence;
   nvdec_status_check check;
   av1_det_state det;
   atomic_int error;
   uint64_t cdf_read_offset;
   uint64_t own_cdf_offset;
   uint64_t primary_cdf_offset;
   uint64_t own_seg_offset;
   uint64_t primary_seg_offset;
   uint64_t seg_size;
   uint32_t gate_value;
   uint8_t default_cdf_category;
   bool layout_changed;
   bool has_primary_cdf;
   bool prev_map;
   bool segment_update_map;
};

static uint8_t* av1_job_input(nv_job* job) {
   return job && job->input && job->input->cpu.ptr ? (uint8_t*)job->input->cpu.ptr : NULL;
}

static void av1_nvdec_job_release(nv_job* job) {
   av1_nvdec_job* state_job = job ? job->backend : NULL;
   if (state_job) {
      nv_fence_clear(&state_job->wait_fence);
      free(state_job);
   }
   if (job) {
      job->backend = NULL;
   }
}

static int av1_worker_wait(av1_state* state, const nv_fence* fence) {
   if (!nv_fence_valid(fence)) {
      return 0;
   }
   for (;;) {
      if (atomic_load_explicit(&state->worker_stop, memory_order_acquire)) {
         return -ECANCELED;
      }
      int rc = nv_fence_wait(fence, 100);
      if (rc != -ETIMEDOUT) {
         return rc;
      }
   }
}

static int av1_worker_stage(av1_nvdec_job* item) {
   nv_job* job = item->job;
   uint8_t* mem = av1_job_input(job);
   nv_decoder_aux* aux = job ? job->aux : NULL;
   if (!mem || !aux || !aux->cpu.ptr) {
      return -EIO;
   }
   uint8_t* base = aux->cpu.ptr;
   if (item->layout_changed) {
      memset(base, 0, (size_t)aux->size);
   }
   const uint8_t* cdf = item->has_primary_cdf ? base + item->primary_cdf_offset : nv_av1_default_cdf(item->default_cdf_category);
   if (!cdf) {
      return -ENOTSUP;
   }
   memcpy(mem + item->cdf_read_offset, cdf, NV_AV1_CDF_BYTES);
   memcpy(base + item->own_cdf_offset, cdf, NV_AV1_CDF_BYTES);
   if (item->prev_map) {
      if (!item->segment_update_map) {
         memcpy(base + item->own_seg_offset, base + item->primary_seg_offset, (size_t)item->seg_size);
      }
   } else if (!item->segment_update_map) {
      memset(base + item->own_seg_offset, 0, (size_t)item->seg_size);
   }
   __asm__ volatile("sfence" ::: "memory");
   return 0;
}

static void* av1_worker_thread(void* arg) {
   av1_state* state = arg;
   for (;;) {
      pthread_mutex_lock(&state->lock);
      while (!atomic_load_explicit(&state->worker_stop, memory_order_acquire) && !state->queue_head) {
         pthread_cond_wait(&state->cond, &state->lock);
      }
      if (atomic_load_explicit(&state->worker_stop, memory_order_acquire)) {
         pthread_mutex_unlock(&state->lock);
         break;
      }
      av1_nvdec_job* current = state->queue_head;
      state->queue_head = current->queued_next;
      if (!state->queue_head) {
         state->queue_tail = NULL;
      }
      current->queued_next = NULL;
      pthread_mutex_unlock(&state->lock);

      int rc = av1_worker_wait(state, &current->wait_fence);
      if (!rc) {
         rc = av1_worker_stage(current);
      }
      atomic_store_explicit(&current->error, rc, memory_order_release);
      if (state->done) {
         (void)rm_semaphore_write(state->done, NVDEC_HOST_GATE, current->gate_value);
      }
      nv_fence_clear(&current->wait_fence);
      nv_job* job = current->job;
      current->job = NULL;
      if (rc == -ECANCELED) {
         pthread_mutex_lock(&state->lock);
         state->stopped_job = job;
         pthread_mutex_unlock(&state->lock);
         break;
      }
      if (job) {
         nv_job_unref(job);
      }
   }
   return NULL;
}

static void av1_worker_join(nv_decoder* dec) {
   av1_state* state = dec ? dec->private_data : NULL;
   if (!state) {
      return;
   }
   pthread_mutex_lock(&state->lock);
   atomic_store_explicit(&state->worker_stop, true, memory_order_release);
   pthread_cond_broadcast(&state->cond);
   pthread_mutex_unlock(&state->lock);
   if (state->worker_started) {
      pthread_join(state->worker, NULL);
      state->worker_started = false;
   }
   if (state->done) {
      rm_semaphore_unref(state->done);
      state->done = NULL;
   }
   pthread_mutex_lock(&state->lock);
   nv_job* stopped_job = state->stopped_job;
   state->stopped_job = NULL;
   av1_nvdec_job* item = state->queue_head;
   state->queue_head = NULL;
   state->queue_tail = NULL;
   pthread_mutex_unlock(&state->lock);
   if (stopped_job) {
      nv_job_unref(stopped_job);
   }
   while (item) {
      av1_nvdec_job* next = item->queued_next;
      item->queued_next = NULL;
      nv_job* job = item->job;
      item->job = NULL;
      if (job) {
         nv_job_unref(job);
      }
      item = next;
   }
}

static void av1_nvdec_job_queued(nv_decoder* dec, nv_job* job) {
   av1_state* state = dec ? dec->private_data : NULL;
   av1_nvdec_job* item = job ? job->backend : NULL;
   if (!state || !item || !state->worker_started) {
      return;
   }
   nv_job_ref(job);
   item->job = job;
   item->queued_next = NULL;
   pthread_mutex_lock(&state->lock);
   if (state->queue_tail) {
      state->queue_tail->queued_next = item;
   } else {
      state->queue_head = item;
   }
   state->queue_tail = item;
   pthread_cond_signal(&state->cond);
   pthread_mutex_unlock(&state->lock);
}

static void av1_nvdec_drain_worker(nv_decoder* dec) {
   av1_worker_join(dec);
}

static int av1_nvdec_retire(nv_decoder* dec, nv_job* job) {
   av1_nvdec_job* state_job = job->backend;
   if (!state_job) {
      return -EINVAL;
   }
   int rc = atomic_load_explicit(&state_job->error, memory_order_acquire);
   if (rc) {
      return rc;
   }
   rc = nvdec_check_status(&state_job->check);
   if (rc) {
      return rc;
   }
   av1_state* current = dec->private_data;
   if (!current) {
      return -EINVAL;
   }
   current->det = state_job->det;
   return 0;
}

static int av1_nvdec_decode(nv_decoder* dec, const nv_picture* picture, const nv_bindings* bindings, nv_job* job) {
   av1_state* state = dec->private_data;
   const nv_picture_av1* pic = (const nv_picture_av1*)picture;
   const nv_bitstream* stream = &picture->stream;
   const nv_layout* layout = bindings->target.layout;
   const rm_profile* profile = &dec->dev->profile;
   bool grain = pic->grain.apply_grain;
   if (!state || !layout || !stream->data || !stream->size || stream->size > UINT32_MAX || pic->tile_count > AV1_MAX_TILES ||
       !pic->tile_count || !pic->setup.stream_len || pic->setup.stream_len < stream->size || layout->plane_count != 2 ||
       layout->object_count != 1 || (pic->setup.enable_fgs != 0) != grain) {
      return -EINVAL;
   }
   /* Stored surfaces and reference scaling use the upscaled width; tile and
    * block geometry use the super-resolution coded width. */
   unsigned upscaled_width = picture->coded.width, height = picture->coded.height;
   unsigned coded_width = pic->coded_width;
   uint32_t fourcc = nv_fourcc_for_420_depth(pic->bit_depth);
   if (!upscaled_width || !height || !coded_width || coded_width > upscaled_width || !fourcc || layout->fourcc != fourcc ||
       pic->setup.superres_upscaled_width != upscaled_width) {
      return -EINVAL;
   }
   if (!pic->setup.superres_is_scaled && pic->setup.scale_denom_minus9) {
      return -EINVAL;
   }
   unsigned bytes_per_sample = pic->bit_depth > 8 ? 2 : 1;
   const nv_plane* y = &layout->planes[0];
   const nv_plane* uv = &layout->planes[1];
   if (y->offset || uv->pitch != y->pitch || !y->pitch || (y->pitch % bytes_per_sample) || (y->pitch & 63) ||
       (uv->offset & (UNIT - 1)) || uv->offset > layout->image_size || layout->image_size > layout->allocation_size ||
       y->pitch / 16 > UINT16_MAX) {
      return -EINVAL;
   }
   if (grain && (!bindings->display.size || !bindings->display.layout || !nv_layout_same_geometry(layout, bindings->display.layout) ||
                 bindings->display.size < bindings->display.layout->allocation_size)) {
      return -EINVAL;
   }
   unsigned stride_units = y->pitch / 16;
   const av1_det_state* visible = av1_visible_det(dec);
   if (!visible) {
      return -EINVAL;
   }
   av1_det_state next = *visible;

   av1_state_entry* active[NV_AV1_REFS_PER_FRAME] = {0};
   int active_index[NV_AV1_REFS_PER_FRAME];
   uint16_t active_hints[NV_AV1_REFS_PER_FRAME] = {0};
   for (unsigned i = 0; i < NV_AV1_REFS_PER_FRAME; ++i) {
      active_index[i] = -1;
   }
   bool protected_slot[STATE_SLOTS] = {0};
   if (!pic->frame_is_intra) {
      for (unsigned slot = 0; slot < NV_AV1_REF_FRAMES; ++slot) {
         const nv_surface* surface = picture->refs[slot];
         if (!surface) {
            continue;
         }
         av1_state_entry* entry = state_find(&next, surface->writer_sequence);
         if (entry) {
            protected_slot[state_index(&next, entry)] = true;
         }
      }
      for (unsigned i = 0; i < NV_AV1_REFS_PER_FRAME; ++i) {
         unsigned slot = pic->ref_frame_idx[i];
         if (slot >= NV_AV1_REF_FRAMES) {
            return -EINVAL;
         }
         const nv_surface* surface = picture->refs[slot];
         if (!surface || !bindings->refs[slot].size || !bindings->refs[slot].va) {
            return -EINVAL;
         }
         av1_state_entry* entry = state_find(&next, surface->writer_sequence);
         if (!entry) {
            return -EINVAL;
         }
         active[i] = entry;
         active_index[i] = (int)state_index(&next, entry);
         active_hints[i] = entry->order_hint;
         protected_slot[state_index(&next, entry)] = true;
      }
   }
   av1_state_entry* primary = NULL;
   int primary_index = -1;
   if (!pic->frame_is_intra && pic->primary_ref_frame >= 0) {
      if (pic->primary_ref_frame >= NV_AV1_REFS_PER_FRAME || !active[pic->primary_ref_frame]) {
         return -EINVAL;
      }
      primary = active[pic->primary_ref_frame];
      primary_index = active_index[pic->primary_ref_frame];
   }

   av1_aux_layout al;
   aux_layout_build(&al, upscaled_width, height);
   bool layout_changed = !next.layout_valid || next.width != upscaled_width || next.height != height ||
                         next.mv_size != al.mv_size || next.seg_size != al.seg_size;
   if (layout_changed && !pic->frame_is_intra) {
      return -EINVAL;
   }
   if (nv_decoder_aux_growth_blocked(dec, picture, al.total)) {
      return -EINVAL;
   }
   /* A layout change gets a fresh allocation so older jobs and the committed
    * state keep their aux contents if this job fails. */
   int rc = layout_changed ? nv_decoder_replace_aux_cpu(dec, al.total) : nv_decoder_reserve_aux_cpu(dec, al.total);
   if (rc) {
      return rc;
   }
   nv_decoder_aux_pin(dec, job);
   if (layout_changed) {
      memset(next.entries, 0, sizeof next.entries);
      next.layout_valid = true;
      next.width = upscaled_width;
      next.height = height;
      next.mv_size = al.mv_size;
      next.seg_size = al.seg_size;
   }

   av1_scratch_layout sl;
   scratch_layout_build(&sl, &al, pic->setup.stream_len);
   nv_decoder_input* workspace = nv_decoder_acquire_input(dec, job, sl.total);
   if (!workspace) {
      return -ENOMEM;
   }
   uint8_t* mem = workspace->cpu.ptr;
   memset(mem, 0, (size_t)sl.total);

   unsigned own = STATE_SLOTS;
   for (unsigned i = 0; i < STATE_SLOTS; ++i) {
      if (!next.entries[i].valid) {
         own = i;
         break;
      }
   }
   if (own == STATE_SLOTS) {
      uint32_t oldest = UINT32_MAX;
      for (unsigned i = 0; i < STATE_SLOTS; ++i) {
         if (protected_slot[i]) {
            continue;
         }
         if (own == STATE_SLOTS || next.entries[i].last_used < oldest) {
            own = i;
            oldest = next.entries[i].last_used;
         }
      }
   }
   if (own == STATE_SLOTS) {
      return -EINVAL;
   }

   unsigned bits = pic->enable_order_hint ? pic->order_hint_bits : 0;
   bool has_primary_cdf = primary != NULL;
   uint8_t default_cdf_category = 0;
   if (!has_primary_cdf) {
      unsigned q = pic->setup.base_qindex;
      default_cdf_category = (uint8_t)((q > 20) + (q > 60) + (q > 120));
      if (!nv_av1_default_cdf(default_cdf_category)) {
         return -ENOTSUP;
      }
   }
   uint64_t own_cdf = aux_cdf_offset(own);
   bool save_cdf = !pic->disable_cdf_update && !pic->disable_frame_end_update_cdf;
   uint64_t cdf_write_off = save_cdf ? own_cdf : sl.cdf_write;

   bool prev_map = primary && primary->has_segment_map;
   uint64_t own_seg = aux_seg_offset(&al, own);
   uint64_t prev_seg_off = sl.dummy;
   if (prev_map) {
      prev_seg_off = aux_seg_offset(&al, (unsigned)primary_index);
   }
   uint64_t own_mv = aux_mv_offset(&al, own);

   nvdec_av1_pic_s desc = pic->setup;
   desc.stream_len = pic->setup.stream_len;
   desc.gptimer_timeout_value = GPTIMER_CYCLES;
   desc.tileformat = 1;
   desc.gob_height = (uint8_t)(layout->gob_height - 1);
   desc.Av1FltTopOffset = 0;
   desc.Av1FltVertOffset = (unsigned)(sl.filter_vert / UNIT);
   desc.Av1CdefVertOffset = (unsigned)(sl.cdef_vert / UNIT);
   desc.Av1HusVertOffset = (unsigned)(sl.hus_vert / UNIT);
   desc.Av1LrVertOffset = (unsigned)(sl.lr_vert / UNIT);
   desc.Av1FgsVertOffset = (unsigned)(sl.fgs_vert / UNIT);
   desc.current_frame.width = (unsigned short)coded_width;
   desc.current_frame.height = (unsigned short)height;
   desc.current_frame.stride[0] = desc.current_frame.stride[1] = (unsigned short)stride_units;
   desc.current_frame.frame_buffer_idx = 0;
   if (profile->video.extended_setup) {
      desc.reserved12 = UINT16_MAX;
      desc.reserved_stat = pic->bit_depth == 8 ? 9 : 50;
   } else {
      desc.reserved12 = 0;
      desc.reserved_stat = 0;
   }

   if (!pic->frame_is_intra) {
      enum { REF_SCALE_ONE = 1 << 14 };
      for (unsigned i = 0; i < NV_AV1_REFS_PER_FRAME; ++i) {
         const av1_state_entry* ref = active[i];
         /* At a 7-bit order-hint wrap, relative distance can be -64 in both
          * directions; do not negate it, since +64 is not representable. */
         int distance = relative_distance(pic->order_hint, ref->order_hint, bits);
         int ref_to_cur = relative_distance(ref->order_hint, pic->order_hint, bits);
         /* Reference surfaces store their upscaled width. Predict from that
          * width into the current coded width before upscaling this frame. */
         unsigned x_scale = ((unsigned)ref->upscaled_width * REF_SCALE_ONE + coded_width / 2) / coded_width;
         desc.ref_frame[i].info = desc.current_frame;
         desc.ref_frame[i].info.width = ref->upscaled_width;
         desc.ref_frame[i].sf = (scale_factors_reference_s){(short)x_scale, REF_SCALE_ONE};
         desc.ref_scaling_enable |= x_scale != REF_SCALE_ONE;
         desc.ref_frame[i].frame_off = (short)distance;
         desc.ref_frame[i].roffset = (short)ref_to_cur;
         desc.ref_frame[i].sign_bias = ref_to_cur > 0;
      }
   } else if (desc.allow_intrabc) {
      for (unsigned i = 0; i < NV_AV1_REFS_PER_FRAME; ++i) {
         desc.ref_frame[i].info = desc.current_frame;
         desc.ref_frame[i].sf = (scale_factors_reference_s){1 << 14, 1 << 14};
      }
   }
   skip_mode_frames(pic, active_hints, &desc);

   uint64_t mv_read[3] = {sl.dummy, sl.dummy, sl.dummy};
   bool mv_read_aux[3] = {false, false, false};
   unsigned temporal_types[3] = {0}, temporal_count = 0, backward = 0;
   unsigned current_mi_cols = 2 * ((coded_width + 7) / 8);
   if (!pic->frame_is_intra && desc.use_ref_frame_mvs) {
      enum { LAST, LAST2, GOLDEN = 3, BWDREF, ALTREF2, ALTREF };
      static const unsigned candidates[] = {LAST, BWDREF, ALTREF2, ALTREF, LAST2};
      for (unsigned k = 0; k < sizeof candidates / sizeof *candidates && temporal_count < 3; ++k) {
         unsigned r = candidates[k];
         const av1_state_entry* ref = active[r];
         if (!ref) {
            continue;
         }
         int distance = relative_distance(pic->order_hint, ref->order_hint, bits);
         if (distance > MAX_FRAME_DISTANCE || distance < -MAX_FRAME_DISTANCE ||
             (r == LAST && ref->ref_hints[ALTREF] == active_hints[GOLDEN]) ||
             (r >= BWDREF && (distance >= 0 || backward == 2)) || (r == LAST2 && backward == 2) || ref->intra ||
             ref->coded_mi_cols != current_mi_cols) {
            continue;
         }
         mv_read[temporal_count] = aux_mv_offset(&al, (unsigned)active_index[r]);
         mv_read_aux[temporal_count] = true;
         temporal_types[temporal_count] = r + 1;
         for (unsigned j = 0; j < NV_AV1_REFS_PER_FRAME; ++j) {
            int ref_distance = relative_distance(ref->order_hint, ref->ref_hints[j], bits);
            desc.mfmv_offset[temporal_count][j] = (short)ref_distance;
            desc.mfmv_side[temporal_count][j] = ref_distance < 0;
         }
         backward += r >= BWDREF;
         ++temporal_count;
      }
   }
   desc.use_temporal0_mvs = temporal_count > 0;
   desc.use_temporal1_mvs = temporal_count > 1;
   desc.use_temporal2_mvs = temporal_count > 2;
   desc.mf1_type = temporal_types[0];
   desc.mf2_type = temporal_types[1];
   desc.mf3_type = temporal_types[2];
   desc.prevsegid_flag = !pic->frame_is_intra && desc.segment_enabled && prev_map;

   memset(mem, 0, SETUP_BYTES);
   memcpy(mem, &desc, sizeof desc);
   if (profile->video.extended_setup) {
      mem[0x244] = (unsigned char)width_units(upscaled_width);
   }
   AV1TileInfo_OLD* tiles = (void*)(mem + TILE_OFFSET);
   uint32_t start = 0;
   for (unsigned i = 0; i < pic->tile_count; ++i) {
      uint32_t end = pic->tile_end[i];
      if (end < start) {
         return -EINVAL;
      }
      tiles[i] = (AV1TileInfo_OLD){
          .width_in_sb = (unsigned char)pic->tile_width_sb[i],
          .height_in_sb = (unsigned char)pic->tile_height_sb[i],
          .tile_start_b0 = (unsigned char)start,
          .tile_start_b1 = (unsigned char)(start >> 8),
          .tile_start_b2 = (unsigned char)(start >> 16),
          .tile_start_b3 = (unsigned char)(start >> 24),
          .tile_end_b0 = (unsigned char)end,
          .tile_end_b1 = (unsigned char)(end >> 8),
          .tile_end_b2 = (unsigned char)(end >> 16),
          .tile_end_b3 = (unsigned char)(end >> 24),
      };
      start = end;
   }
   if (start != stream->size) {
      return -EINVAL;
   }
   for (unsigned i = 0; i < NV_AV1_REFS_PER_FRAME; ++i) {
      memcpy(mem + GLOBAL_MODEL_OFFSET + i * 32, pic->global_model[i], 32);
   }
   memset(mem + FILM_GRAIN_OFFSET, 0, STATUS_OFFSET - FILM_GRAIN_OFFSET);
   if (grain) {
      memcpy(mem + FILM_GRAIN_OFFSET, &pic->grain_memory, sizeof pic->grain_memory);
   }
   memset(mem + sl.stream, 0, sl.stream_size);
   memcpy(mem + sl.stream, stream->data, stream->size);
   __asm__ volatile("sfence" ::: "memory");

   uint64_t mem_va = workspace->gpu.va, aux_va = dec->aux->gpu.va;
   uint64_t target = bindings->target.va;
   uint64_t display = grain ? bindings->display.va : target;
   const nv_plane* display_uv = grain ? &bindings->display.layout->planes[1] : uv;
   uint64_t refs[NV_AV1_REFS_PER_FRAME];
   for (unsigned i = 0; i < NV_AV1_REFS_PER_FRAME; ++i) {
      if (pic->frame_is_intra) {
         refs[i] = target;
      } else {
         unsigned slot = pic->ref_frame_idx[i];
         refs[i] = bindings->refs[slot].va;
      }
   }
   uint64_t addresses = mem_va | aux_va | target | (target + uv->offset) | uv->offset;
   if (grain) {
      addresses |= display | (display + display_uv->offset) | display_uv->offset;
   }
   for (unsigned i = 0; i < NV_AV1_REFS_PER_FRAME; ++i) {
      addresses |= refs[i] | (refs[i] + uv->offset);
   }
   if ((addresses & (UNIT - 1)) || (addresses >> 40) || ((mem_va + sl.total - 1) >> 40) ||
       ((aux_va + al.total - 1) >> 40) || ((target + layout->allocation_size - 1) >> 40) ||
       (grain && ((display + bindings->display.layout->allocation_size - 1) >> 40))) {
      return -EOVERFLOW;
   }
   for (unsigned i = 0; i < NV_AV1_REFS_PER_FRAME; ++i) {
      if ((refs[i] + layout->allocation_size - 1) >> 40) {
         return -EOVERFLOW;
      }
   }

   uint32_t control = DRF_DEF(C9B0, _SET_CONTROL_PARAMS, _CODEC_TYPE, _AV1) | DRF_NUM(C9B0, _SET_CONTROL_PARAMS, _GPTIMER_ON, 1) |
                      DRF_NUM(C9B0, _SET_CONTROL_PARAMS, _ERR_CONCEAL_ON, 1) | DRF_NUM(C9B0, _SET_CONTROL_PARAMS, _MBTIMER_ON, 1) |
                      DRF_NUM(C9B0, _SET_CONTROL_PARAMS, _EVENT_TRACE_LOGGING_ON, 1) |
                      DRF_DEF(C9B0, _SET_CONTROL_PARAMS, _TESTRUN_ENV, _PROD_RUN);
   bool wide = profile->video.wide_addresses;
   uint32_t words[512];
   nv_cmd_writer writer;
   channel_writer_init(&writer, words, sizeof words / sizeof *words);
#define METHOD(method, value) rc = nvdec_method(&writer, (method), (value))
#define ADDRESS(method, va) rc = nvdec_address(&writer, (method), (va), wide)
#define PLANE_PAIR(n, va)                                                                        \
   do {                                                                                          \
      ADDRESS(NVC9B0_SET_PICTURE_LUMA_OFFSET##n, (va));                                         \
      if (!rc) {                                                                                 \
         ADDRESS(NVC9B0_SET_PICTURE_CHROMA_OFFSET##n, (va) + uv->offset);                        \
      }                                                                                          \
   } while (0)
   rc = 0;
   METHOD(NVC9B0_SET_APPLICATION_ID, AV1_APPLICATION);
   if (!rc) METHOD(NVC9B0_SET_CONTROL_PARAMS, control);
   if (!rc) ADDRESS(NVC9B0_SET_DRV_PIC_SETUP_OFFSET, mem_va);
   if (!rc) ADDRESS(NVC9B0_SET_IN_BUF_BASE_OFFSET, mem_va + sl.stream);
   for (unsigned i = 0; i < NV_AV1_REFS_PER_FRAME && !rc; ++i) {
      uint64_t va = refs[i];
      switch (i) {
         case 0: PLANE_PAIR(0, va); break;
         case 1: PLANE_PAIR(1, va); break;
         case 2: PLANE_PAIR(2, va); break;
         case 3: PLANE_PAIR(3, va); break;
         case 4: PLANE_PAIR(4, va); break;
         case 5: PLANE_PAIR(5, va); break;
         case 6: PLANE_PAIR(6, va); break;
      }
   }
   if (!rc) ADDRESS(NVC9B0_SET_COLOC_DATA_OFFSET, mem_va + sl.dummy);
   if (!rc) ADDRESS(NVC9B0_SET_NVDEC_STATUS_OFFSET, mem_va + STATUS_OFFSET);
   if (!rc) METHOD(NVC9B0_SET_PICTURE_INDEX, 0);
   if (!rc) ADDRESS(NVC9B0_SET_TILE_SIZE_BUF_OFFSET, mem_va + TILE_OFFSET);
   if (!rc) ADDRESS(NVC9B0_AV1_SET_GLOBAL_MODEL_BUF_OFFSET, mem_va + GLOBAL_MODEL_OFFSET);
   if (!rc) ADDRESS(NVC9B0_AV1_SET_FILM_GRAIN_BUF_OFFSET, mem_va + FILM_GRAIN_OFFSET);
   if (!rc) ADDRESS(NVC9B0_AV1_SET_SEGMENT_READ_BUF_OFFSET, prev_map ? aux_va + prev_seg_off : mem_va + sl.dummy);
   if (!rc) ADDRESS(NVC9B0_AV1_SET_SEGMENT_WRITE_BUF_OFFSET, aux_va + own_seg);
   if (!rc) ADDRESS(NVC9B0_AV1_SET_COL_MV0_READ_BUF_OFFSET, (mv_read_aux[0] ? aux_va : mem_va) + mv_read[0]);
   if (!rc) ADDRESS(NVC9B0_AV1_SET_COL_MV1_READ_BUF_OFFSET, (mv_read_aux[1] ? aux_va : mem_va) + mv_read[1]);
   if (!rc) ADDRESS(NVC9B0_AV1_SET_COL_MV2_READ_BUF_OFFSET, (mv_read_aux[2] ? aux_va : mem_va) + mv_read[2]);
   if (!rc) ADDRESS(NVC9B0_AV1_SET_COL_MVWRITE_BUF_OFFSET, aux_va + own_mv);
   if (!rc) ADDRESS(NVC9B0_SET_FILTER_BUFFER_OFFSET, mem_va + sl.filter);
   if (!rc) ADDRESS(NVC9B0_SET_INTRA_TOP_BUF_OFFSET, mem_va + sl.intra_top);
   if (!rc) ADDRESS(NVC9B0_AV1_SET_PROB_TAB_READ_BUF_OFFSET, mem_va + sl.cdf_read);
   if (!rc) ADDRESS(NVC9B0_AV1_SET_PROB_TAB_WRITE_BUF_OFFSET, (save_cdf ? aux_va : mem_va) + cdf_write_off);
   if (!rc && profile->video.scratch_4dc) {
      ADDRESS(0x4dc, mem_va + sl.filter_unknown);
   }
   if (!rc) PLANE_PAIR(8, target);
   if (!rc && (wide || grain)) {
      ADDRESS(NVC9B0_SET_DISPLAY_BUF_LUMA_OFFSET, display);
      if (!rc) ADDRESS(NVC9B0_SET_DISPLAY_BUF_CHROMA_OFFSET, display + display_uv->offset);
   }
   if (!rc) METHOD(NVC9B0_EXECUTE, DRF_DEF(C9B0, _EXECUTE, _NOTIFY, _DISABLE));
#undef PLANE_PAIR
#undef ADDRESS
#undef METHOD
   if (rc) {
      return rc;
   }
   uint32_t target_sequence = dec->sequence + 1;
   next.entries[own] = (av1_state_entry){
       .valid = true,
       .intra = pic->frame_is_intra,
       .has_segment_map = pic->setup.segment_enabled && (pic->setup.segment_update_map || prev_map),
       .sequence = target_sequence,
       .last_used = ++next.use_counter,
       .order_hint = pic->order_hint,
       .upscaled_width = (uint16_t)upscaled_width,
       .coded_mi_cols = current_mi_cols,
   };
   if (!pic->frame_is_intra) {
      memcpy(next.entries[own].ref_hints, active_hints, sizeof next.entries[own].ref_hints);
   }
   av1_nvdec_job* state_job = calloc(1, sizeof *state_job);
   if (!state_job) {
      return -ENOMEM;
   }
   const nvdec_status_s* status = (const void*)(mem + STATUS_OFFSET);
   state_job->check = (nvdec_status_check){
       .status = status,
   };
   state_job->det = next;
   atomic_init(&state_job->error, 0);
   state_job->cdf_read_offset = sl.cdf_read;
   state_job->own_cdf_offset = own_cdf;
   state_job->primary_cdf_offset = primary ? aux_cdf_offset((unsigned)primary_index) : 0;
   state_job->own_seg_offset = own_seg;
   state_job->primary_seg_offset = prev_map ? prev_seg_off : 0;
   state_job->seg_size = al.seg_size;
   state_job->gate_value = target_sequence;
   state_job->default_cdf_category = default_cdf_category;
   state_job->layout_changed = layout_changed;
   state_job->has_primary_cdf = has_primary_cdf;
   state_job->prev_map = prev_map;
   state_job->segment_update_map = pic->setup.segment_update_map;
   nv_job* tail = nv_decoder_state_tail(dec);
   if (tail) {
      rc = nv_job_add_dependency(job, tail);
      if (rc) {
         free(state_job);
         return rc;
      }
      rc = nv_fence_copy(&state_job->wait_fence, &tail->decode_fence);
      if (rc) {
         free(state_job);
         return rc;
      }
   }
   job->backend = state_job;
   job->release_backend = av1_nvdec_job_release;
   job->next_state = &state_job->det;
   rc = nvdec_submit_with_host_gate(dec, &writer, bindings, job);
   if (!rc) {
      nv_decoder_state_tail_set(dec, job);
   }
   return rc;
}

const nv_decoder_ops nv_av1_nvdec_ops = {
   .name = "av1_nvdec",
   .codec = NV_DECODE_CODEC_AV1,
   .probe = nvdec_probe_nv12,
   .open = av1_nvdec_open,
   .plan = av1_nvdec_plan,
   .reference_compatible = nv_decode_matching_reference,
   .decode = av1_nvdec_decode,
   .retire = av1_nvdec_retire,
   .close = av1_nvdec_close,
   .job_queued = av1_nvdec_job_queued,
   .drain_worker = av1_nvdec_drain_worker,
   .async_safe = true,
};
