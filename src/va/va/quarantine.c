#include "quarantine.h"

#include <stdlib.h>
#include <string.h>

#include "driver.h"
#include "log.h"
#include "video/surface.h"

typedef struct nv_quarantine_node {
   struct nv_quarantine_node* next;
   nv_decoder_guard decoder;
   nv_surface* surfaces[NV_MAX_REFERENCES + 2];
   unsigned surface_count;
   nv_surface_storage* storages[6];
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

   nv_surface_storage* storages[6];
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

bool nv_quarantine_add_storages(nv_driver* drv, nv_surface_storage* const* storages, unsigned count) {
   if (!drv || !storages || !count || count > 6) {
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
