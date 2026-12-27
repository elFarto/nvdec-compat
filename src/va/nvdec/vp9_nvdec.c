#include "vp9_nvdec.h"

#include <drm_fourcc.h>
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include <classes/video/clc9b0.h>

#include "copy.h"
#include "drm/layout.h"
#include "layout.h"
#include "nvdec.h"
#include "vp9_probs.h"
#include "video/vp9.h"

enum {
   UNIT = 256,
   /* Unnamed 0x4dc buffer from CFB0 traces. The public clc9b0.h methods
    * jump from 0x4d8 to 0x500. VP9 inter pictures fault when the writable
    * address is missing; Pascal C2B0 traces omit the method entirely. */
   NVDEC_SET_BLK_BUF_OFFSET = 0x4dc,
   GPTIMER_CYCLES = 0x04d3f640,
   SETUP_RESERVE = 0x200,
   MAX_TILE_ENTRIES = (64 + 1) * (4 + 1),
   SEGMAP_BYTES_PER_SB = 32,
   MV_BYTES_PER_SB = 2048,
   INTRA_TOP_BYTES_PER_SB = 2048,
   INTRA_TOP_MIN = 65536,
   BLOCK_BYTES = 16384,
};

_Static_assert(sizeof(nvdec_vp9_pic_s) == 0x100, "VP9 descriptor ABI");
_Static_assert(offsetof(nvdec_vp9_pic_s, v1) == 0xec, "VP9 extension offset");
_Static_assert(SETUP_RESERVE >= sizeof(nvdec_vp9_pic_s) && SETUP_RESERVE > 0x108 + 4, "VP9 setup extension");

enum vp9_constants {
   VP9_CONTEXTS = 4,
};

typedef struct vp9_tile_geometry {
   uint16_t width_sb, height_sb;
} vp9_tile_geometry;

typedef struct vp9_workspace {
   unsigned width, height, w64, h64, fmax;
   uint64_t seg_size, mv_size, filter_size, intra_size, blk_size;
   uint64_t seg[2], mv[2], filter, intra, blk, total;
} vp9_workspace;

typedef struct vp9_input {
   uint64_t setup, tiles, probs, counts, status, compressed, stream, total;
} vp9_input;

typedef struct vp9_det_state {
   bool have_last, last_key, last_show;
   unsigned last_width, last_height;
   bool seg_absolute;
   uint8_t seg_tree[7], seg_pred[3];
   uint8_t seg_enable[8][4];
   int16_t seg_data[8][4];
   int8_t lf_ref[4], lf_mode[2];
   bool seg_index, mv_index;
   bool workspace_valid;
   unsigned ws_width, ws_height, ws_fmax;
   uint64_t ws_bytes;
} vp9_det_state;

typedef struct vp9_nvdec_job vp9_nvdec_job;

typedef struct vp9_state {
   nvdec_vp9EntropyProbs_t contexts[VP9_CONTEXTS];
   nvdec_vp9EntropyProbs_t initial;
   vp9_det_state det;
   nv_copy_context worker_copy;
   rm_semaphore* done;
   pthread_t worker;
   pthread_mutex_t lock;
   pthread_cond_t cond;
   bool worker_started;
   atomic_bool worker_stop;
   vp9_nvdec_job* queue_head;
   vp9_nvdec_job* queue_tail;
   nv_job* stopped_job;
} vp9_state;

static void* vp9_worker_thread(void* arg);
static void vp9_worker_join(nv_decoder* dec);

static uint64_t align_unit(uint64_t bytes) {
   return (bytes + UNIT - 1) & ~(uint64_t)(UNIT - 1);
}

static unsigned max_tile_columns(unsigned w64) {
   unsigned maxlog = 1;
   while ((w64 >> maxlog) >= 4) {
      ++maxlog;
   }
   return 1u << (maxlog - 1);
}

static void workspace_build(vp9_workspace* ws, unsigned width, unsigned height) {
   memset(ws, 0, sizeof *ws);
   ws->width = width;
   ws->height = height;
   ws->w64 = (width + 63) / 64;
   ws->h64 = (height + 63) / 64;
   unsigned tile_columns = max_tile_columns(ws->w64);
   ws->fmax = tile_columns > 1 ? tile_columns - 1 : 1;
   ws->seg_size = align_unit((uint64_t)ws->w64 * ws->h64 * SEGMAP_BYTES_PER_SB);
   ws->mv_size = align_unit((uint64_t)ws->w64 * ws->h64 * MV_BYTES_PER_SB);
   ws->filter_size = (3072ull + 256) * ws->h64 * ws->fmax + 8192ull * (ws->w64 + 2);
   ws->intra_size = (uint64_t)ws->w64 * INTRA_TOP_BYTES_PER_SB;
   if (ws->intra_size < INTRA_TOP_MIN) {
      ws->intra_size = INTRA_TOP_MIN;
   }
   ws->blk_size = (uint64_t)((width + 127) / 128 + 1) * BLOCK_BYTES;
   ws->seg[0] = 0;
   ws->seg[1] = ws->seg_size;
   ws->mv[0] = align_unit(ws->seg[1] + ws->seg_size);
   ws->mv[1] = ws->mv[0] + ws->mv_size;
   ws->filter = align_unit(ws->mv[1] + ws->mv_size);
   ws->intra = align_unit(ws->filter + ws->filter_size);
   ws->blk = align_unit(ws->intra + ws->intra_size);
   ws->total = align_unit(ws->blk + ws->blk_size);
}

static void input_build(vp9_input* in, uint32_t frame_size, uint32_t compressed_size) {
   in->setup = 0;
   in->tiles = align_unit(SETUP_RESERVE);
   in->probs = align_unit(in->tiles + align_unit((uint64_t)MAX_TILE_ENTRIES * sizeof(vp9_tile_geometry)));
   in->counts = align_unit(in->probs + sizeof(nvdec_vp9EntropyProbs_t));
   in->status = align_unit(in->counts + sizeof(nvdec_vp9EntropyCounts_t));
   in->compressed = align_unit(in->status + sizeof(nvdec_status_s));
   in->stream = align_unit(in->compressed + compressed_size);
   in->total = in->stream + frame_size;
}

static const vp9_det_state* vp9_visible_det(const nv_decoder* dec) {
   if (!dec || !dec->private_data) {
      return NULL;
   }
   nv_job* tail = nv_decoder_state_tail(dec);
   const vp9_state* state = dec->private_data;
   return tail && tail->next_state ? (const vp9_det_state*)tail->next_state : &state->det;
}

static bool vp9_picture_independent(const nv_picture_vp9* pic) {
   return pic->key_frame || pic->intra_only || pic->error_resilient;
}

static bool vp9_aux_clear_plan(const nv_decoder* dec, const nv_picture_vp9* pic, const vp9_workspace* ws, bool grow,
                               bool* layout_changed, bool* clear_seg) {
   const vp9_det_state* state = vp9_visible_det(dec);
   if (!state) {
      return false;
   }
   bool layout = grow || !state->workspace_valid || state->ws_width != pic->setup.width || state->ws_height != pic->setup.height ||
                 state->ws_fmax != ws->fmax;
   bool seg = vp9_picture_independent(pic) || !state->have_last || pic->setup.width != state->last_width ||
              pic->setup.height != state->last_height;
   if (layout_changed) {
      *layout_changed = layout;
   }
   if (clear_seg) {
      *clear_seg = seg;
   }
   return layout || seg;
}

static bool vp9_aux_grow_needed(const nv_decoder* dec, const vp9_workspace* ws) {
   return !dec->aux || dec->aux->size < ws->total || !dec->aux->cpu.base;
}

static int vp9_nvdec_open(nv_decoder* dec) {
   vp9_state* state = calloc(1, sizeof *state);
   if (!state) {
      return -ENOMEM;
   }
   vp9_reset_probabilities(&state->initial);
   for (unsigned i = 0; i < VP9_CONTEXTS; ++i) {
      state->contexts[i] = state->initial;
   }
   state->det.lf_ref[0] = 1;
   state->det.lf_ref[2] = -1;
   state->det.lf_ref[3] = -1;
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
   rc = nv_copy_init(&state->worker_copy, dec->dev);
   if (rc) {
      pthread_cond_destroy(&state->cond);
      pthread_mutex_destroy(&state->lock);
      free(state);
      return rc;
   }
   rc = nvdec_open(dec, NVC9B0_SET_APPLICATION_ID_ID_VP9);
   if (rc) {
      nv_copy_close(&state->worker_copy);
      pthread_cond_destroy(&state->cond);
      pthread_mutex_destroy(&state->lock);
      free(state);
      return rc;
   }
   dec->private_data = state;
   rc = rm_semaphore_ref(dec->done);
   if (!rc) {
      state->done = dec->done;
      rc = pthread_create(&state->worker, NULL, vp9_worker_thread, state);
      if (!rc) {
         state->worker_started = true;
      } else {
         rm_semaphore_unref(state->done);
         state->done = NULL;
      }
   }
   return rc;
}

static void vp9_nvdec_close(nv_decoder* dec) {
   vp9_state* state = dec->private_data;
   if (state) {
      vp9_worker_join(dec);
      pthread_cond_destroy(&state->cond);
      pthread_mutex_destroy(&state->lock);
      free(state);
      dec->private_data = NULL;
   }
   nv_decoder_release(dec);
}

static int vp9_nvdec_plan(const nv_decoder* dec, const nv_picture* picture, const nv_surface_alloc* dst, const nv_surface_alloc* display_dst,
                          nv_decode_plan* out) {
   const nv_picture_vp9* pic = (const nv_picture_vp9*)picture;
   return nvdec_plan_semiplanar(dec, picture, dst, display_dst, nv_fourcc_for_420_depth(pic->bit_depth), out);
}

static int prepare_tiles(vp9_tile_geometry* geometry, unsigned width, unsigned height, unsigned log2_cols, unsigned log2_rows, const uint8_t* payload,
                         size_t bytes) {
   if (log2_cols > 6 || log2_rows > 2) {
      return -EINVAL;
   }
   unsigned cols = 1u << log2_cols, rows = 1u << log2_rows;
   unsigned width_sb = (width + 63) / 64, height_sb = (height + 63) / 64;
   if (cols > width_sb || rows > height_sb) {
      return -EINVAL;
   }
   for (unsigned i = 1; i < rows * cols; ++i) {
      if (bytes < 4) {
         return -EINVAL;
      }
      uint32_t count = ((uint32_t)payload[0] << 24) | ((uint32_t)payload[1] << 16) | ((uint32_t)payload[2] << 8) | payload[3];
      if (!count || count > bytes - 4) {
         return -EINVAL;
      }
      payload += 4 + count;
      bytes -= 4 + count;
   }
   if (!bytes) {
      return -EINVAL;
   }
   if (cols == 1 && rows == 1) {
      *geometry = (vp9_tile_geometry){(uint16_t)width_sb, (uint16_t)height_sb};
      return 1;
   }
   unsigned count = 0;
   for (unsigned y = 0; y <= rows; ++y) {
      unsigned row = y % rows;
      unsigned row_height = (row + 1) * height_sb / rows - row * height_sb / rows;
      for (unsigned x = 0; x <= cols; ++x) {
         unsigned col = x % cols;
         unsigned col_width = (col + 1) * width_sb / cols - col * width_sb / cols;
         geometry[count++] = (vp9_tile_geometry){(uint16_t)col_width, (uint16_t)row_height};
      }
   }
   return (int)count;
}

typedef struct vp9_nvdec_job {
   struct vp9_nvdec_job* queued_next;
   nv_job* job;
   vp9_det_state det;
   nvdec_vp9EntropyProbs_t working;
   nvdec_vp9_pic_s desc;
   atomic_int error;
   uint64_t status_offset, counts_offset, setup_offset, probs_offset, compressed_offset;
   uint64_t clear_address, clear_bytes;
   uint32_t compressed_bytes;
   uint32_t gate_value;
   unsigned context_idx, reset_index;
   bool key, intra_only, show_frame;
   bool refresh_frame_context, frame_parallel_decoding;
   bool seg_enabled;
   bool reset_all, reset_one;
} vp9_nvdec_job;

static uint8_t* vp9_job_input(nv_job* job) {
   return job && job->input && job->input->cpu.ptr ? (uint8_t*)job->input->cpu.ptr : NULL;
}

static int vp9_worker_wait(vp9_state* state, const nv_fence* fence) {
   if (!nv_fence_valid(fence)) {
      return -EINVAL;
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

static void vp9_worker_adapt(vp9_state* state, vp9_nvdec_job* item, const uint8_t* mem) {
   if (item->reset_all) {
      for (unsigned i = 0; i < VP9_CONTEXTS; ++i) {
         state->contexts[i] = state->initial;
      }
   } else if (item->reset_one) {
      state->contexts[item->reset_index] = state->initial;
   }
   if (!item->refresh_frame_context) {
      return;
   }
   if (item->frame_parallel_decoding) {
      state->contexts[item->context_idx].a = item->working.a;
      return;
   }
   nvdec_vp9EntropyProbs_t adapted = state->contexts[item->context_idx];
   vp9_adapt_probabilities(&adapted, (const void*)(mem + item->counts_offset), &item->desc);
   if (item->key || item->intra_only) {
      memcpy(&adapted.a, &item->working.a, offsetof(nvdec_vp9AdaptiveEntropyProbs_t, probCoeffs));
   }
   state->contexts[item->context_idx] = adapted;
}

static int vp9_worker_clear(vp9_state* state, vp9_nvdec_job* item) {
   if (!item->clear_bytes) {
      return 0;
   }
   if (!state->worker_copy.dev || !state->done) {
      return -ECANCELED;
   }
   nv_fence clear = {0};
   int rc = nv_fence_assign(&clear, state->done, NVDEC_CLEARED, item->gate_value);
   if (rc) {
      return rc;
   }
   rc = nv_copy_memset(&state->worker_copy, item->clear_address, item->clear_bytes, NULL, &clear);
   if (!rc) {
      for (;;) {
         if (atomic_load_explicit(&state->worker_stop, memory_order_acquire)) {
            rc = -ECANCELED;
            break;
         }
         rc = nv_fence_wait(&clear, 100);
         if (rc != -ETIMEDOUT) {
            break;
         }
      }
   }
   nv_fence_clear(&clear);
   return rc;
}

static int vp9_worker_prepare(vp9_state* state, vp9_nvdec_job* item) {
   uint8_t* mem = vp9_job_input(item->job);
   if (!mem) {
      return -ECANCELED;
   }
   nvdec_vp9EntropyProbs_t contexts[VP9_CONTEXTS];
   memcpy(contexts, state->contexts, sizeof contexts);
   if (item->reset_all) {
      for (unsigned i = 0; i < VP9_CONTEXTS; ++i) {
         contexts[i] = state->initial;
      }
   } else if (item->reset_one) {
      contexts[item->reset_index] = state->initial;
   }
   nvdec_vp9EntropyProbs_t working = contexts[item->context_idx];
   nvdec_vp9_pic_s desc = item->desc;
   int rc = vp9_update_probabilities(&working, mem + item->compressed_offset, item->compressed_bytes, &desc);
   if (!rc && item->seg_enabled) {
      memcpy(working.mb_segment_tree_probs, item->det.seg_tree, sizeof item->det.seg_tree);
      memcpy(working.segment_pred_probs, item->det.seg_pred, sizeof item->det.seg_pred);
   }
   item->working = working;
   item->desc = desc;
   memcpy(mem + item->setup_offset, &desc, sizeof desc);
   memcpy(mem + item->probs_offset, &working, sizeof working);
   __asm__ volatile("sfence" ::: "memory");
   return rc;
}

static void* vp9_worker_thread(void* arg) {
   vp9_state* state = arg;
   for (;;) {
      pthread_mutex_lock(&state->lock);
      while (!atomic_load_explicit(&state->worker_stop, memory_order_acquire) && !state->queue_head) {
         pthread_cond_wait(&state->cond, &state->lock);
      }
      if (atomic_load_explicit(&state->worker_stop, memory_order_acquire)) {
         pthread_mutex_unlock(&state->lock);
         break;
      }
      vp9_nvdec_job* current = state->queue_head;
      state->queue_head = current->queued_next;
      if (!state->queue_head) {
         state->queue_tail = NULL;
      }
      current->queued_next = NULL;
      pthread_mutex_unlock(&state->lock);

      int rc = vp9_worker_prepare(state, current);
      if (!rc) {
         rc = vp9_worker_clear(state, current);
      }
      atomic_store_explicit(&current->error, rc, memory_order_release);
      if (state->done) {
         (void)rm_semaphore_write(state->done, NVDEC_HOST_GATE, current->gate_value);
      }
      int wait_rc = vp9_worker_wait(state, &current->job->decode_fence);
      if (wait_rc == 0) {
         int prepare_error = atomic_load_explicit(&current->error, memory_order_acquire);
         uint8_t* mem = vp9_job_input(current->job);
         if (!prepare_error && mem) {
            nvdec_status_check check = {
                .status = (const void*)(mem + current->status_offset),
                .require_nonzero = true,
            };
            if (nvdec_check_status(&check) == 0) {
               vp9_worker_adapt(state, current, mem);
            }
         }
      }
      nv_job* job = current->job;
      current->job = NULL;
      if (wait_rc == -ECANCELED) {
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

static void vp9_worker_join(nv_decoder* dec) {
   vp9_state* state = dec ? dec->private_data : NULL;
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
   if (state->worker_copy.dev) {
      int stop_rc = nv_copy_cancel(&state->worker_copy);
      if (!stop_rc) {
         nv_copy_close(&state->worker_copy);
      } else {
         nv_channel* channel = NULL;
         rm_semaphore* timeline = NULL;
         nv_copy_orphan(&state->worker_copy, &channel, &timeline);
         if (!dec->guard.dev) {
            dec->guard.dev = dec->dev;
         }
         dec->guard.worker_copy = channel;
         dec->guard.worker_timeline = timeline;
      }
   }
   if (state->done) {
      rm_semaphore_unref(state->done);
      state->done = NULL;
   }
   pthread_mutex_lock(&state->lock);
   nv_job* stopped_job = state->stopped_job;
   state->stopped_job = NULL;
   vp9_nvdec_job* item = state->queue_head;
   state->queue_head = NULL;
   state->queue_tail = NULL;
   pthread_mutex_unlock(&state->lock);
   if (stopped_job) {
      nv_job_unref(stopped_job);
   }
   while (item) {
      vp9_nvdec_job* next = item->queued_next;
      item->queued_next = NULL;
      nv_job* job = item->job;
      item->job = NULL;
      if (job) {
         nv_job_unref(job);
      }
      item = next;
   }
}

static void vp9_nvdec_job_queued(nv_decoder* dec, nv_job* job) {
   vp9_state* state = dec ? dec->private_data : NULL;
   vp9_nvdec_job* item = job ? job->backend : NULL;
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

static void vp9_nvdec_drain_worker(nv_decoder* dec) {
   vp9_worker_join(dec);
}

static int vp9_nvdec_retire(nv_decoder* dec, nv_job* job) {
   vp9_nvdec_job* state_job = job->backend;
   if (!state_job) {
      return -EINVAL;
   }
   int rc = atomic_load_explicit(&state_job->error, memory_order_acquire);
   if (rc) {
      return rc;
   }
   uint8_t* mem = vp9_job_input(job);
   if (!mem) {
      return -EIO;
   }
   nvdec_status_check check = {
       .status = (const void*)(mem + state_job->status_offset),
       .require_nonzero = true,
   };
   rc = nvdec_check_status(&check);
   if (rc) {
      return rc;
   }
   vp9_state* state = dec->private_data;
   if (!state) {
      return -EINVAL;
   }
   state->det = state_job->det;
   return 0;
}

static int vp9_nvdec_decode(nv_decoder* dec, const nv_picture* picture, const nv_bindings* bindings, nv_job* job) {
   vp9_state* state = dec->private_data;
   const nv_picture_vp9* pic = (const nv_picture_vp9*)picture;
   const nv_bitstream* stream = &picture->stream;
   const nv_layout* layout = bindings->target.layout;
   const rm_profile* profile = &dec->dev->profile;
   if (!state || !layout || !stream->data || stream->size != pic->frame_size || pic->frame_size > UINT32_MAX || pic->header_size > stream->size ||
       pic->first_partition_size > stream->size - pic->header_size || pic->tile_offset != pic->header_size + pic->first_partition_size ||
       pic->tile_offset >= stream->size || !pic->setup.width || !pic->setup.height) {
      return -EINVAL;
   }
   unsigned width = pic->setup.width, height = pic->setup.height;
   uint32_t fourcc = nv_fourcc_for_420_depth(pic->bit_depth);
   if (!fourcc || layout->fourcc != fourcc || layout->plane_count != 2 || layout->object_count != 1) {
      return -EINVAL;
   }
   unsigned bytes_per_sample = pic->bit_depth > 8 ? 2 : 1;
   const nv_plane *y = &layout->planes[0], *uv = &layout->planes[1];
   if (y->offset || uv->pitch != y->pitch || (y->pitch & 63) || (uv->offset & (UNIT - 1)) || !y->pitch || y->pitch / bytes_per_sample > UINT16_MAX ||
       uv->offset > layout->image_size || layout->image_size > layout->allocation_size) {
      return -EINVAL;
   }
   bool key = pic->key_frame != 0;
   bool intra = key || pic->intra_only;
   uint64_t refs[3] = {bindings->target.va, bindings->target.va, bindings->target.va};
   if (!intra) {
      for (unsigned i = 0; i < 3; ++i) {
         if (!bindings->refs[i].size || !bindings->refs[i].va) {
            return -EINVAL;
         }
         refs[i] = bindings->refs[i].va;
      }
      if (!pic->ref_width[0] || !pic->ref_width[1] || !pic->ref_width[2] || !pic->ref_height[0] || !pic->ref_height[1] || !pic->ref_height[2]) {
         return -EINVAL;
      }
   }

   const vp9_det_state* visible = vp9_visible_det(dec);
   nv_job* tail = nv_decoder_state_tail(dec);

   vp9_workspace ws;
   workspace_build(&ws, width, height);
   bool grow = vp9_aux_grow_needed(dec, &ws);
   if (grow) {
      int rc = nv_decoder_reserve_aux_cpu(dec, ws.total);
      if (rc) {
         return rc;
      }
   }
   nv_decoder_aux_pin(dec, job);
   bool layout_changed = false, clear_seg = false;
   (void)vp9_aux_clear_plan(dec, pic, &ws, grow, &layout_changed, &clear_seg);
   uint64_t aux_va = dec->aux->gpu.va;
   uint64_t clear_address = 0, clear_bytes = 0;
   if (layout_changed) {
      clear_address = aux_va;
      clear_bytes = dec->aux->size;
   } else if (clear_seg) {
      clear_address = aux_va + ws.seg[0];
      clear_bytes = ws.seg[1] + ws.seg_size - ws.seg[0];
   }

   vp9_det_state next = *visible;
   bool independence = vp9_picture_independent(pic);
   if (independence) {
      next.lf_ref[0] = 1;
      next.lf_ref[1] = 0;
      next.lf_ref[2] = -1;
      next.lf_ref[3] = -1;
      memset(next.lf_mode, 0, sizeof next.lf_mode);
      next.seg_absolute = false;
      memset(next.seg_tree, 0, sizeof next.seg_tree);
      memset(next.seg_pred, 0, sizeof next.seg_pred);
      memset(next.seg_enable, 0, sizeof next.seg_enable);
      memset(next.seg_data, 0, sizeof next.seg_data);
   }
   if (pic->lf_delta_enabled && pic->lf_delta_updated) {
      for (unsigned i = 0; i < 4; ++i) {
         if (pic->lf_ref_update[i]) {
            next.lf_ref[i] = pic->lf_ref_delta[i];
         }
      }
      for (unsigned i = 0; i < 2; ++i) {
         if (pic->lf_mode_update[i]) {
            next.lf_mode[i] = pic->lf_mode_delta[i];
         }
      }
   }
   if (pic->seg_enabled) {
      if (pic->seg_update_data) {
         next.seg_absolute = pic->seg_absolute;
         memcpy(next.seg_enable, pic->seg_feature_enable, sizeof next.seg_enable);
         memcpy(next.seg_data, pic->seg_feature_data, sizeof next.seg_data);
      }
      if (pic->seg_update_map) {
         memcpy(next.seg_tree, pic->seg_tree_probs, sizeof next.seg_tree);
         if (pic->seg_temporal_update) {
            memcpy(next.seg_pred, pic->seg_pred_probs, sizeof next.seg_pred);
         }
      }
   }
   unsigned context_idx = (key || pic->intra_only || pic->error_resilient) ? 0 : pic->frame_context_idx;
   if (context_idx >= VP9_CONTEXTS) {
      return -EINVAL;
   }
   bool reset_all = key || pic->error_resilient || (pic->intra_only && pic->reset_frame_context == 3);
   bool reset_one = !reset_all && pic->intra_only && pic->reset_frame_context == 2;
   int rc;
   nvdec_vp9_pic_s desc = pic->setup;
   desc.prevIsKeyFrame = visible->have_last && visible->last_key;
   desc.prevShowFrame = visible->have_last && visible->last_show;
   desc.resolutionChange = !visible->have_last || width != visible->last_width || height != visible->last_height;
   desc.modeRefLfEnabled = pic->lf_delta_enabled;
   memcpy(desc.mbRefLfDelta, next.lf_ref, sizeof next.lf_ref);
   memcpy(desc.mbModeLfDelta, next.lf_mode, sizeof next.lf_mode);
   desc.comp_pred_mode = 0;
   desc.comp_fixed_ref = 0;
   desc.comp_var_ref[0] = desc.comp_var_ref[1] = 0;
   if (!intra) {
      desc.ref0_width = pic->ref_width[0];
      desc.ref0_height = pic->ref_height[0];
      desc.ref1_width = pic->ref_width[1];
      desc.ref1_height = pic->ref_height[1];
      desc.ref2_width = pic->ref_width[2];
      desc.ref2_height = pic->ref_height[2];
      unsigned short stride = (unsigned short)(y->pitch / bytes_per_sample);
      desc.ref0_stride[0] = desc.ref0_stride[1] = stride;
      desc.ref1_stride[0] = desc.ref1_stride[1] = stride;
      desc.ref2_stride[0] = desc.ref2_stride[1] = stride;
   }
   if (pic->seg_enabled) {
      desc.segmentEnabled = 1;
      desc.segmentMapUpdate = pic->seg_update_map;
      desc.segmentMapTemporalUpdate = pic->seg_update_map && pic->seg_temporal_update;
      desc.segmentFeatureMode = next.seg_absolute;
      memcpy(desc.segmentFeatureEnable, next.seg_enable, sizeof next.seg_enable);
      memcpy(desc.segmentFeatureData, next.seg_data, sizeof next.seg_data);
   }
   unsigned log2_cols = (unsigned char)pic->setup.log2_tile_columns;
   unsigned log2_rows = (unsigned char)pic->setup.log2_tile_rows;
   unsigned f1 = log2_cols > 1 ? (1u << log2_cols) - 1 : 1;
   if (f1 > ws.fmax) {
      return -EINVAL;
   }
   desc.Vp9BsdCtrlOffset = (unsigned int)(12ull * ws.h64 * f1);
   desc.v1.Vp9FltAboveOffset = (unsigned int)(13ull * ws.h64 * f1);
   desc.v1.bit_depth = pic->bit_depth;
   desc.tileformat = 1;
   desc.gob_height = (uint8_t)(layout->gob_height - 1);
   desc.gptimer_timeout_value = GPTIMER_CYCLES;
   desc.reserved1[2] = profile->video.extended_setup ? (unsigned char)(3u * ((pic->bit_depth - 8) / 2)) : 0;
   desc.reserved5 = pic->bit_depth == 8 ? profile->video.native_nv12 : (profile->video.extended_setup ? 2 : 0);
   desc.stream_len = pic->frame_size;
   desc.width = (unsigned short)width;
   desc.height = (unsigned short)height;
   desc.framestride[0] = desc.framestride[1] = (unsigned short)(y->pitch / bytes_per_sample);

   vp9_input in;
   input_build(&in, pic->frame_size, pic->first_partition_size);
   nv_decoder_input* workspace = nv_decoder_acquire_input(dec, job, in.total);
   if (!workspace) {
      return -ENOMEM;
   }
   uint64_t base = workspace->gpu.va;
   uint64_t dest = bindings->target.va;
   uint64_t addresses = base | aux_va | dest | refs[0] | refs[1] | refs[2] | uv->offset;
   if (((base | aux_va) & (UNIT - 1)) || (addresses & (UNIT - 1)) || ((base + in.total - 1) >> 40) || ((aux_va + ws.total - 1) >> 40) ||
       ((dest + layout->allocation_size - 1) >> 40) || ((clear_bytes && ((clear_address + clear_bytes - 1) >> 40)))) {
      return -EOVERFLOW;
   }
   uint8_t* mem = workspace->cpu.ptr;
   memset(mem, 0, in.stream);
   vp9_tile_geometry* tiles = (vp9_tile_geometry*)(mem + in.tiles);
   int tile_count = prepare_tiles(tiles, width, height, log2_cols, log2_rows, stream->data + pic->tile_offset, stream->size - pic->tile_offset);
   if (tile_count < 0) {
      return tile_count;
   }
   (void)tile_count;
   memcpy(mem + in.compressed, stream->data + pic->header_size, pic->first_partition_size);
   uint32_t extension = profile->video.extended_setup ? (width + 127) / 128 + 1 : profile->video.vp9_extension;
   memcpy(mem + in.setup + 0x108, &extension, sizeof extension);
   size_t copied = stream->size - pic->tile_offset;
   memcpy(mem + in.stream, stream->data + pic->tile_offset, copied);
   memset(mem + in.stream + copied, 0, pic->frame_size - copied);
   __asm__ volatile("sfence" ::: "memory");

   uint32_t control = DRF_DEF(C9B0, _SET_CONTROL_PARAMS, _CODEC_TYPE, _VP9) | DRF_NUM(C9B0, _SET_CONTROL_PARAMS, _GPTIMER_ON, 1) |
                      DRF_NUM(C9B0, _SET_CONTROL_PARAMS, _ERR_CONCEAL_ON, 1) | DRF_NUM(C9B0, _SET_CONTROL_PARAMS, _MBTIMER_ON, 1) |
                      DRF_NUM(C9B0, _SET_CONTROL_PARAMS, _EVENT_TRACE_LOGGING_ON, 1);
   uint64_t seg_read = aux_va + (visible->seg_index ? ws.seg[1] : ws.seg[0]);
   uint64_t seg_write = aux_va + (visible->seg_index ? ws.seg[0] : ws.seg[1]);
   uint64_t mv_read = aux_va + (visible->mv_index ? ws.mv[1] : ws.mv[0]);
   uint64_t mv_write = aux_va + (visible->mv_index ? ws.mv[0] : ws.mv[1]);
   const struct {
      uint32_t method, value;
   } commands[] = {
       {NVC9B0_SET_CONTROL_PARAMS, control},
       {NVC9B0_SET_DRV_PIC_SETUP_OFFSET, (uint32_t)((base + in.setup) >> 8)},
       {NVC9B0_SET_IN_BUF_BASE_OFFSET, (uint32_t)((base + in.stream) >> 8)},
       {NVC9B0_VP9_SET_TILE_SIZE_BUF_OFFSET, (uint32_t)((base + in.tiles) >> 8)},
       {NVC9B0_VP9_SET_PROB_TAB_BUF_OFFSET, (uint32_t)((base + in.probs) >> 8)},
       {NVC9B0_VP9_SET_CTX_COUNTER_BUF_OFFSET, (uint32_t)((base + in.counts) >> 8)},
       {NVC9B0_VP9_SET_SEGMENT_READ_BUF_OFFSET, (uint32_t)(seg_read >> 8)},
       {NVC9B0_VP9_SET_SEGMENT_WRITE_BUF_OFFSET, (uint32_t)(seg_write >> 8)},
       {NVC9B0_VP9_SET_COL_MVREAD_BUF_OFFSET, (uint32_t)(mv_read >> 8)},
       {NVC9B0_VP9_SET_COL_MVWRITE_BUF_OFFSET, (uint32_t)(mv_write >> 8)},
       {NVC9B0_VP9_SET_FILTER_BUFFER_OFFSET, (uint32_t)((aux_va + ws.filter) >> 8)},
       {NVDEC_SET_BLK_BUF_OFFSET, profile->video.scratch_4dc ? (uint32_t)((aux_va + ws.blk) >> 8) : 0},
       {NVC9B0_SET_INTRA_TOP_BUF_OFFSET, profile->video.intra_top ? (uint32_t)((aux_va + ws.intra) >> 8) : 0},
       {NVC9B0_SET_NVDEC_STATUS_OFFSET, (uint32_t)((base + in.status) >> 8)},
       {NVC9B0_SET_PICTURE_INDEX, dec->sequence + 1},
       {NVC9B0_SET_PICTURE_LUMA_OFFSET0, (uint32_t)(refs[0] >> 8)},
       {NVC9B0_SET_PICTURE_CHROMA_OFFSET0, (uint32_t)((refs[0] + uv->offset) >> 8)},
       {NVC9B0_SET_PICTURE_LUMA_OFFSET1, (uint32_t)(refs[1] >> 8)},
       {NVC9B0_SET_PICTURE_CHROMA_OFFSET1, (uint32_t)((refs[1] + uv->offset) >> 8)},
       {NVC9B0_SET_PICTURE_LUMA_OFFSET2, (uint32_t)(refs[2] >> 8)},
       {NVC9B0_SET_PICTURE_CHROMA_OFFSET2, (uint32_t)((refs[2] + uv->offset) >> 8)},
       {NVC9B0_SET_PICTURE_LUMA_OFFSET3, (uint32_t)(dest >> 8)},
       {NVC9B0_SET_PICTURE_CHROMA_OFFSET3, (uint32_t)((dest + uv->offset) >> 8)},
       {NVC9B0_EXECUTE, DRF_DEF(C9B0, _EXECUTE, _NOTIFY, _DISABLE) | DRF_NUM(C9B0, _EXECUTE, _AWAKEN, 1)},
   };
   enum { command_count = sizeof commands / sizeof *commands };
   uint32_t words[2 * command_count];
   nv_cmd_writer writer;
   channel_writer_init(&writer, words, 2 * command_count);
   for (unsigned i = 0; i < command_count; ++i) {
      if ((commands[i].method == NVDEC_SET_BLK_BUF_OFFSET && !profile->video.scratch_4dc) ||
          (commands[i].method == NVC9B0_SET_INTRA_TOP_BUF_OFFSET && !profile->video.intra_top)) {
         continue;
      }
      rc = nvdec_method(&writer, commands[i].method, commands[i].value);
      if (rc) {
         return rc;
      }
   }
   if (pic->seg_enabled && pic->seg_update_map) {
      next.seg_index = !next.seg_index;
   }
   next.mv_index = !next.mv_index;
   next.last_width = width;
   next.last_height = height;
   next.last_key = key;
   next.last_show = pic->show_frame;
   next.have_last = true;
   next.workspace_valid = true;
   next.ws_width = width;
   next.ws_height = height;
   next.ws_fmax = ws.fmax;
   next.ws_bytes = ws.total;
   if (tail) {
      rc = nv_job_add_dependency(job, tail);
      if (rc) {
         return rc;
      }
   }
   vp9_nvdec_job* state_job = calloc(1, sizeof *state_job);
   if (!state_job) {
      return -ENOMEM;
   }
   state_job->det = next;
   state_job->desc = desc;
   atomic_init(&state_job->error, 0);
   state_job->status_offset = in.status;
   state_job->counts_offset = in.counts;
   state_job->setup_offset = in.setup;
   state_job->probs_offset = in.probs;
   state_job->compressed_offset = in.compressed;
   state_job->clear_address = clear_address;
   state_job->clear_bytes = clear_bytes;
   state_job->compressed_bytes = pic->first_partition_size;
   state_job->context_idx = context_idx;
   state_job->key = key;
   state_job->intra_only = pic->intra_only;
   state_job->show_frame = pic->show_frame;
   state_job->refresh_frame_context = pic->refresh_frame_context;
   state_job->frame_parallel_decoding = pic->frame_parallel_decoding;
   state_job->seg_enabled = pic->seg_enabled;
   state_job->reset_all = reset_all;
   state_job->reset_one = reset_one;
   state_job->reset_index = pic->frame_context_idx;
   state_job->gate_value = dec->sequence + 1;
   job->backend = state_job;
   /* Deterministic ping-pong, loop-filter and workspace fields are visible to
    * the next queued submission. A per-context worker computes and adapts the
    * entropy context after the preceding decode fence and releases the host
    * gate for this job before NVDEC starts it. */
   job->next_state = &state_job->det;
   rc = nvdec_submit_with_host_gate(dec, &writer, bindings, job);
   if (!rc) {
      nv_decoder_state_tail_set(dec, job);
   }
   return rc;
}

const nv_decoder_ops nv_vp9_nvdec_ops = {
    .name = "vp9_nvdec",
    .codec = NV_DECODE_CODEC_VP9,
    .probe = nvdec_probe_nv12,
    .open = vp9_nvdec_open,
    .plan = vp9_nvdec_plan,
    .reference_compatible = nv_decode_matching_reference,
    .decode = vp9_nvdec_decode,
    .retire = vp9_nvdec_retire,
    .close = vp9_nvdec_close,
    .job_queued = vp9_nvdec_job_queued,
    .drain_worker = vp9_nvdec_drain_worker,
    .async_safe = true,
};
