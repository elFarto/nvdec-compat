#include "quarantine.h"

#include <stdlib.h>
#include <string.h>

#include "driver.h"
#include "log.h"
#include "video/input.h"
#include "video/surface.h"

enum { NV_QUARANTINE_MAX_STORAGES = NV_JOB_MAX_STORAGES };

typedef struct nv_quarantine_node {
   struct nv_quarantine_node* next;
   nv_decoder_guard decoder;
   nv_decoder_aux* aux;
   nv_surface* surfaces[NV_MAX_REFERENCES + 2];
   unsigned surface_count;
   nv_surface_storage* storages[NV_QUARANTINE_MAX_STORAGES];
   unsigned storage_count;
} nv_quarantine_node;

bool nv_quarantine_add(nv_driver* drv, const nv_picture* pic, const nv_surface_update* target, const nv_surface_update* display_target,
                       nv_decoder_guard* guard) {
   if (!drv || !guard) {
      NV_LOG(NV_LOG_ERROR, "no driver to own quarantined resources");
      return false;
   }
   nv_surface* surfaces[NV_MAX_REFERENCES + 2];
   unsigned surface_count = 0;
   if (pic) {
      if (pic->target) {
         surfaces[surface_count++] = pic->target;
      }
      if (pic->display_target) {
         surfaces[surface_count++] = pic->display_target;
      }
      for (unsigned i = 0; i < NV_MAX_REFERENCES; ++i) {
         if (pic->refs[i]) {
            surfaces[surface_count++] = pic->refs[i];
         }
      }
   }

   nv_surface_storage* storages[NV_QUARANTINE_MAX_STORAGES];
   unsigned storage_count = 0;
   const nv_surface_update* updates[] = {target, display_target};
   for (unsigned i = 0; i < sizeof updates / sizeof *updates; ++i) {
      if (!updates[i]) {
         continue;
      }
      nv_surface_storage* slots[] = {
          updates[i]->presentation,
          updates[i]->decode,
          updates[i]->display,
      };
      for (unsigned j = 0; j < sizeof slots / sizeof *slots; ++j) {
         if (slots[j]) {
            storages[storage_count++] = slots[j];
         }
      }
   }

   nv_quarantine_node* node = calloc(1, sizeof *node);
   if (!node) {
      /* Leave the detached guard in the decoder rather than freeing memory
       * that DMA may still access. */
      NV_LOG(NV_LOG_ERROR, "failed to track quarantined decoder resources; retaining until teardown");
      return false;
   }
   for (unsigned i = 0; i < surface_count; ++i) {
      surface_ref(surfaces[i]);
   }
   for (unsigned i = 0; i < storage_count; ++i) {
      surface_storage_ref(storages[i]);
   }
   nv_decoder_guard_move(&node->decoder, guard);
   if (!node->decoder.dev) {
      node->decoder.dev = drv->rm;
   }
   node->surface_count = surface_count;
   node->storage_count = storage_count;
   memcpy(node->surfaces, surfaces, surface_count * sizeof *surfaces);
   memcpy(node->storages, storages, storage_count * sizeof *storages);

   pthread_mutex_lock(&drv->lock);
   node->next = drv->quarantine;
   drv->quarantine = node;
   pthread_mutex_unlock(&drv->lock);
   NV_LOG(NV_LOG_ERROR, "quarantined failed decoder until teardown (%u surface(s), %u storage(s))", surface_count, storage_count);
   return true;
}

bool nv_quarantine_add_job(nv_driver* drv, nv_job* job, nv_decoder_guard* guard) {
   if (!drv || !job || !guard) {
      return false;
   }
   nv_quarantine_node* node = calloc(1, sizeof *node);
   if (!node) {
      NV_LOG(NV_LOG_ERROR, "failed to track quarantined job resources; retaining decoder guard");
      return false;
   }
   unsigned surface_count = 0;
   for (unsigned i = 0; i < job->target_count; ++i) {
      if (job->targets[i]) {
         surface_ref(job->targets[i]);
         node->surfaces[surface_count++] = job->targets[i];
      }
   }
   for (unsigned i = 0; i < NV_MAX_REFERENCES; ++i) {
      if (job->references[i]) {
         surface_ref(job->references[i]);
         node->surfaces[surface_count++] = job->references[i];
      }
   }
   for (unsigned i = 0; i < job->storage_count; ++i) {
      surface_storage_ref(job->storages[i]);
      node->storages[i] = job->storages[i];
   }
   node->storage_count = job->storage_count;
   nv_decoder_guard_move(&node->decoder, guard);
   if (!node->decoder.dev) {
      node->decoder.dev = drv->rm;
   }
   if (job->aux) {
      nv_decoder_aux_ref(job->aux);
      node->aux = job->aux;
   }
   if (job->input) {
      nv_decoder_input_detach(job->input, &node->decoder.gpu, &node->decoder.cpu, &node->decoder.memory);
      job->input = NULL;
   }
   node->surface_count = surface_count;
   pthread_mutex_lock(&drv->lock);
   node->next = drv->quarantine;
   drv->quarantine = node;
   pthread_mutex_unlock(&drv->lock);
   NV_LOG(NV_LOG_ERROR, "quarantined failed job until teardown (%u surface(s), %u storage(s))", surface_count, node->storage_count);
   return true;
}

bool nv_quarantine_add_storages(nv_driver* drv, nv_surface_storage* const* storages, unsigned count) {
   if (!drv || !storages || !count || count > NV_QUARANTINE_MAX_STORAGES) {
      return false;
   }
   for (unsigned i = 0; i < count; ++i) {
      if (!storages[i]) {
         return false;
      }
   }
   nv_quarantine_node* node = calloc(1, sizeof *node);
   if (!node) {
      NV_LOG(NV_LOG_ERROR, "failed to track quarantined copy storage; retaining until teardown");
      return false;
   }
   for (unsigned i = 0; i < count; ++i) {
      surface_storage_ref(storages[i]);
   }
   node->storage_count = count;
   memcpy(node->storages, storages, count * sizeof *storages);

   pthread_mutex_lock(&drv->lock);
   node->next = drv->quarantine;
   drv->quarantine = node;
   pthread_mutex_unlock(&drv->lock);
   NV_LOG(NV_LOG_ERROR, "quarantined failed copy until teardown (%u storage(s))", count);
   return true;
}

void nv_quarantine_release_all(nv_driver* drv) {
   if (!drv) {
      return;
   }
   nv_quarantine_node* node = drv->quarantine;
   drv->quarantine = NULL;
   while (node) {
      nv_quarantine_node* next = node->next;
      nv_decoder_guard_release(&node->decoder);
      nv_decoder_aux_unref(node->aux);
      for (unsigned i = 0; i < node->storage_count; ++i) {
         surface_storage_unref(node->storages[i]);
      }
      for (unsigned i = 0; i < node->surface_count; ++i) {
         surface_unref(node->surfaces[i]);
      }
      free(node);
      node = next;
   }
}
