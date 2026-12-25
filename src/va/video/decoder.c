#include "decoder.h"

#include <errno.h>

#include "nvdec/av1_nvdec.h"
#include "nvdec/h264_mspdec.h"
#include "nvdec/h264_nvdec.h"
#include "nvdec/h264_new_nvdec.h"
#include "nvdec/hevc_nvdec.h"
#include "nvdec/mpeg2_mspdec.h"
#include "nvdec/mpeg2_nvdec.h"
#include "nvdec/mpeg4_mspdec.h"
#include "nvdec/mpeg4_nvdec.h"
#include "nvdec/vc1_mspdec.h"
#include "nvdec/vc1_nvdec.h"
#include "nvdec/vp8_nvdec.h"
#include "nvdec/vp9_nvdec.h"

const nv_decoder_ops* nv_decoder_select(enum nv_decode_codec codec, const rm_profile* profile, bool cross_gpu) {
   static const nv_decoder_ops* const backends[] = {
       &nv_mpeg2_nvdec_ops, &nv_mpeg4_nvdec_ops, &nv_mpeg4_mspdec_ops, &nv_mpeg2_mspdec_ops, &nv_vc1_nvdec_ops,
       &nv_h264_new_nvdec_ops, &nv_h264_nvdec_ops, &nv_h264_mspdec_ops, &nv_hevc_nvdec_ops, &nv_vc1_mspdec_ops, &nv_vp8_nvdec_ops, &nv_vp9_nvdec_ops, &nv_av1_nvdec_ops,
   };
   for (size_t i = 0; i < sizeof backends / sizeof *backends; ++i) {
      const nv_decoder_ops* ops = backends[i];
      if (ops->codec == codec && ops->probe(profile, cross_gpu)) {
         return ops;
      }
   }
   return NULL;
}

int nv_decoder_start(nv_decoder* dec) {
   if (dec->opened) {
      return 0;
   }
   int rc = dec->ops->open(dec);
   if (rc) {
      dec->ops->close(dec);
      return rc;
   }
   dec->opened = true;
   return 0;
}

void nv_decoder_close(nv_decoder* dec) {
   if (dec->opened) {
      dec->ops->close(dec);
      dec->opened = false;
   }
}

void nv_decoder_guard_move(nv_decoder_guard* dst, nv_decoder_guard* src) {
   if (!dst || !src || dst == src) {
      return;
   }
   rm_device* dev = src->dev;
   if (dev) {
      rm_memory_gpu_move(dev, &dst->aux, &src->aux);
      rm_memory_gpu_move(dev, &dst->gpu, &src->gpu);
   } else {
      dst->aux = src->aux;
      dst->gpu = src->gpu;
      src->aux = (rm_gpu_mapping){0};
      src->gpu = (rm_gpu_mapping){0};
   }
   dst->dev = src->dev;
   dst->present = src->present;
   dst->reconstruct = src->reconstruct;
   dst->channel = src->channel;
   dst->done = src->done;
   dst->aux_cpu = src->aux_cpu;
   dst->memory = src->memory;
   dst->cpu = src->cpu;
   *src = (nv_decoder_guard){0};
}

void nv_decoder_detach(nv_decoder* dec, nv_decoder_guard* guard) {
   if (!dec || !guard) {
      return;
   }
   *guard = (nv_decoder_guard){
       .dev = dec->dev,
       .present = dec->present,
       .reconstruct = dec->reconstruct,
       .channel = dec->channel,
       .done = dec->done,
       .aux_cpu = dec->aux_cpu,
       .memory = dec->memory,
       .cpu = dec->cpu,
   };
   if (dec->dev) {
      rm_memory_gpu_move(dec->dev, &guard->aux, &dec->aux);
      rm_memory_gpu_move(dec->dev, &guard->gpu, &dec->gpu);
   } else {
      guard->aux = dec->aux;
      guard->gpu = dec->gpu;
      dec->aux = (rm_gpu_mapping){0};
      dec->gpu = (rm_gpu_mapping){0};
   }
   dec->present = NULL;
   dec->reconstruct = NULL;
   dec->channel = NULL;
   dec->done = NULL;
   dec->aux_cpu = (rm_cpu_mapping){0};
   dec->memory = NULL;
   dec->cpu = (rm_cpu_mapping){0};
}

void nv_decoder_guard_release(nv_decoder_guard* guard) {
   if (!guard || !guard->dev) {
      return;
   }
   rm_device* dev = guard->dev;
   if (guard->present) {
      channel_destroy(guard->present);
   }
   if (guard->reconstruct) {
      channel_destroy(guard->reconstruct);
   }
   if (guard->channel) {
      channel_destroy(guard->channel);
   }
   if (guard->done) {
      rm_semaphore_destroy(guard->done);
   }
   rm_memory* aux_memory = guard->aux.region.memory;
   if (guard->aux.va) {
      rm_memory_gpu_unmap(dev, &guard->aux);
   }
   if (guard->aux_cpu.base) {
      rm_memory_cpu_unmap(aux_memory, &guard->aux_cpu);
   }
   if (aux_memory) {
      rm_memory_unref(aux_memory);
   }
   if (guard->gpu.va) {
      rm_memory_gpu_unmap(dev, &guard->gpu);
   }
   if (guard->cpu.base) {
      rm_memory_cpu_unmap(guard->memory, &guard->cpu);
   }
   if (guard->memory) {
      rm_memory_unref(guard->memory);
   }
   *guard = (nv_decoder_guard){0};
}

static void release_input(nv_decoder* dec) {
   if (dec->gpu.va) {
      rm_memory_gpu_unmap(dec->dev, &dec->gpu);
   }
   if (dec->cpu.base) {
      rm_memory_cpu_unmap(dec->memory, &dec->cpu);
   }
   if (dec->memory) {
      rm_memory_unref(dec->memory);
   }
   dec->memory = NULL;
   dec->cpu = (rm_cpu_mapping){0};
   dec->gpu = (rm_gpu_mapping){0};
}

static void release_aux(nv_decoder* dec) {
   rm_memory* memory = dec->aux.region.memory;
   if (dec->aux.va) {
      rm_memory_gpu_unmap(dec->dev, &dec->aux);
   }
   if (dec->aux_cpu.base) {
      rm_memory_cpu_unmap(memory, &dec->aux_cpu);
   }
   if (memory) {
      rm_memory_unref(memory);
   }
   dec->aux = (rm_gpu_mapping){0};
   dec->aux_cpu = (rm_cpu_mapping){0};
}

bool nv_decoder_aux_growth_blocked(const nv_decoder* dec, const nv_picture* pic, uint64_t bytes) {
   return (nv_picture_has_references(pic) || pic->part == NV_SECOND_FIELD) && dec->aux.region.size < bytes;
}

int nv_decoder_reserve_aux(nv_decoder* dec, uint64_t bytes) {
   if (dec->aux.region.size >= bytes) {
      return 0;
   }
   if (bytes > UINT64_MAX - 0xffff) {
      return -EOVERFLOW;
   }
   bytes = (bytes + 0xffff) & ~0xffffull;
   rm_memory* memory = NULL;
   int rc = rm_memory_alloc(dec->dev, RM_MEMORY_KIND_LOCAL, bytes, 65536, RM_MEMORY_CONTIGUOUS | RM_MEMORY_PERSISTENT | RM_MEMORY_IGNORE_BANK, &memory);
   if (rc) {
      return rc;
   }
   rm_gpu_mapping aux = {0};
   rm_region region = {.memory = memory, .size = bytes};
   rc = rm_memory_gpu_map(dec->dev, region, RM_GPU_MAP_4KB | RM_GPU_MAP_DEFER_TLB, &aux);
   if (rc) {
      rm_memory_unref(memory);
      return rc;
   }
   /* Previous jobs are synchronous and already complete. Keep the old
    * region until the replacement is fully allocated and mapped. */
   release_aux(dec);
   rm_memory_gpu_move(dec->dev, &dec->aux, &aux);
   return 0;
}

int nv_decoder_reserve_aux_cpu(nv_decoder* dec, uint64_t bytes) {
   if (dec->aux.region.size >= bytes && dec->aux_cpu.base) {
      return 0;
   }
   if (bytes > UINT64_MAX - 0xffff) {
      return -EOVERFLOW;
   }
   bytes = (bytes + 0xffff) & ~0xffffull;
   rm_memory* memory = NULL;
   int rc = rm_memory_alloc(dec->dev, RM_MEMORY_KIND_SYSTEM, bytes, 0, RM_MEMORY_NONCONTIGUOUS | RM_MEMORY_CACHED, &memory);
   if (rc) {
      return rc;
   }
   rm_cpu_mapping cpu = {0};
   rc = rm_memory_cpu_map(memory, 0, bytes, &cpu);
   if (rc) {
      rm_memory_unref(memory);
      return rc;
   }
   rm_gpu_mapping aux = {0};
   rm_region region = {.memory = memory, .size = bytes};
   rc = rm_memory_gpu_map(dec->dev, region, RM_GPU_MAP_4KB | RM_GPU_MAP_COHERENT | RM_GPU_MAP_DEFER_TLB, &aux);
   if (rc) {
      rm_memory_cpu_unmap(memory, &cpu);
      rm_memory_unref(memory);
      return rc;
   }
   /* Previous jobs are synchronous and already complete. Keep the old
    * region until the replacement is fully allocated and mapped. */
   release_aux(dec);
   dec->aux_cpu = cpu;
   rm_memory_gpu_move(dec->dev, &dec->aux, &aux);
   return 0;
}

void nv_decoder_release(nv_decoder* dec) {
   nv_fence_clear(&dec->completion);
   nv_decoder_guard guard;
   nv_decoder_detach(dec, &guard);
   nv_decoder_guard_release(&guard);
   if (dec->guard.dev) {
      nv_decoder_guard_release(&dec->guard);
   }
   *dec = (nv_decoder){
       .ops = dec->ops,
       .dev = dec->dev,
       .copy = dec->copy,
       .coded = dec->coded,
   };
}

bool nv_decoder_cancel(nv_decoder* dec, nv_channel* const* queued, unsigned count) {
   bool stopped = true;
   for (unsigned i = 0; i < count; ++i) {
      if (queued[i] && channel_stop(queued[i], true)) {
         stopped = false;
      }
   }
   if (stopped) {
      nv_decoder_close(dec);
      dec->failed = true;
      return true;
   }
   /* RM could not prove the channel is idle. Keep every channel and
    * GPU-visible allocation alive until teardown. */
   dec->failed = true;
   nv_decoder_detach(dec, &dec->guard);
   dec->quarantined = true;
   return false;
}

int nv_decoder_reserve(nv_decoder* dec, uint64_t bytes) {
   if (dec->gpu.region.size >= bytes) {
      return 0;
   }
   if (bytes > UINT64_MAX - 0xffff) {
      return -EOVERFLOW;
   }
   bytes = (bytes + 0xffff) & ~0xffffull;
   rm_memory* memory = NULL;
   int rc = rm_memory_alloc(dec->dev, RM_MEMORY_KIND_SYSTEM, bytes, 0, RM_MEMORY_NONCONTIGUOUS | RM_MEMORY_CACHED, &memory);
   if (rc) {
      return rc;
   }
   rm_cpu_mapping cpu = {0};
   rc = rm_memory_cpu_map(memory, 0, bytes, &cpu);
   if (rc) {
      rm_memory_unref(memory);
      return rc;
   }
   rm_gpu_mapping gpu = {0};
   rm_region region = {.memory = memory, .size = bytes};
   rc = rm_memory_gpu_map(dec->dev, region, RM_GPU_MAP_4KB | RM_GPU_MAP_COHERENT | RM_GPU_MAP_DEFER_TLB, &gpu);
   if (rc) {
      rm_memory_cpu_unmap(memory, &cpu);
      rm_memory_unref(memory);
      return rc;
   }
   /* One synchronous job, so the old input is idle here. */
   release_input(dec);
   dec->memory = memory;
   dec->cpu = cpu;
   rm_memory_gpu_move(dec->dev, &dec->gpu, &gpu);
   return 0;
}
