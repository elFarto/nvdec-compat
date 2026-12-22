#include "quarantine.h"

#include <stdlib.h>
#include <string.h>

#include "driver.h"
#include "log.h"
#include "video/surface.h"

typedef struct nv_quarantine_node {
    struct nv_quarantine_node *next;
    nv_decoder_guard decoder;
    nv_surface *surfaces[NV_MAX_REFERENCES + 2];
    unsigned surface_count;
    nv_surface_storage *storages[6];
    unsigned storage_count;
} nv_quarantine_node;

void nv_quarantine_add(nv_driver *drv, const nv_picture *pic,
                       const nv_surface_update *target,
                       const nv_surface_update *display_target,
                       nv_decoder_guard *guard)
{
    nv_surface *surfaces[NV_MAX_REFERENCES + 2];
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

    nv_surface_storage *storages[6];
    unsigned storage_count = 0;
    const nv_surface_update *updates[] = { target, display_target };
    for (unsigned i = 0; i < sizeof updates / sizeof *updates; ++i) {
        if (!updates[i]) {
            continue;
        }
        nv_surface_storage *slots[] = {
            updates[i]->presentation, updates[i]->decode, updates[i]->display,
        };
        for (unsigned j = 0; j < sizeof slots / sizeof *slots; ++j) {
            if (slots[j]) {
                storages[storage_count++] = slots[j];
            }
        }
    }

    nv_decoder_guard saved = guard ? *guard : (nv_decoder_guard){0};
    if (guard) {
        *guard = (nv_decoder_guard){0};
    }
    for (unsigned i = 0; i < surface_count; ++i) {
        surface_ref(surfaces[i]);
    }
    for (unsigned i = 0; i < storage_count; ++i) {
        surface_storage_ref(storages[i]);
    }

    nv_quarantine_node *node = calloc(1, sizeof *node);
    if (!node) {
        /* Keep the extra references and detached wrapper state unreachable
         * rather than freeing memory that DMA may still access. */
        NV_LOG(NV_LOG_ERROR,
               "failed to track quarantined decoder resources; retaining until exit");
        return;
    }
    node->decoder = saved;
    node->surface_count = surface_count;
    node->storage_count = storage_count;
    memcpy(node->surfaces, surfaces, surface_count * sizeof *surfaces);
    memcpy(node->storages, storages, storage_count * sizeof *storages);

    if (!drv) {
        NV_LOG(NV_LOG_ERROR, "no driver to own quarantined resources");
        return;
    }
    pthread_mutex_lock(&drv->lock);
    node->next = drv->quarantine;
    drv->quarantine = node;
    pthread_mutex_unlock(&drv->lock);
    NV_LOG(NV_LOG_ERROR,
           "quarantined failed decoder until teardown (%u surface(s), %u storage(s))",
           surface_count, storage_count);
}

void nv_quarantine_release_all(nv_driver *drv)
{
    if (!drv) {
        return;
    }
    nv_quarantine_node *node = drv->quarantine;
    drv->quarantine = NULL;
    while (node) {
        nv_quarantine_node *next = node->next;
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
