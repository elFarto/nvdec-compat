#ifndef NV_VA_QUARANTINE_H
#define NV_VA_QUARANTINE_H

#include "video/decoder.h"
#include "video/picture.h"
#include "video/plan.h"

typedef struct nv_driver nv_driver;

/* Retain every GPU-visible allocation a failed job could have accessed.
 * Takes ownership of the detached decoder guard. */
void nv_quarantine_add(nv_driver *drv, const nv_picture *pic,
                       const nv_surface_update *target,
                       const nv_surface_update *display_target,
                       nv_decoder_guard *guard);
/* Release retained wrappers after RM client teardown has quiesced the GPU. */
void nv_quarantine_release_all(nv_driver *drv);

#endif
