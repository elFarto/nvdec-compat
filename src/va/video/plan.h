#ifndef NV_VIDEO_PLAN_H
#define NV_VIDEO_PLAN_H

#include "video/decoder.h"
#include "video/presentation.h"

enum nv_storage_action {
    NV_STORAGE_KEEP,
    NV_STORAGE_ALLOCATE,
    NV_STORAGE_SHARE, /* take a reference to the other role */
};

typedef struct nv_surface_plan {
    nv_surface_alloc presentation;
    nv_decode_plan decode; /* unused on export */
    enum nv_storage_action presentation_action;
    enum nv_storage_action decode_action;
} nv_surface_plan;

/* Planning is allocation-free. Keep the surface locked from planning through
 * finish, including the reference surfaces for a decode. */
int nv_surface_plan_decode(const nv_presentation_policy *policy, const nv_decoder *dec,
                           const nv_picture *pic, nv_surface_plan *plan);
int nv_surface_plan_export(const nv_presentation_policy *policy, const nv_surface *surface,
                           bool write, nv_surface_plan *plan);

/* Unchanged slots are borrowed. Changed slots hold provisional references
 * until the caller commits or discards the update. */
typedef struct nv_surface_update {
    nv_surface *surface;
    nv_surface_storage *presentation;
    nv_surface_storage *decode;
} nv_surface_update;

int nv_surface_stage_locked(nv_surface *surface, const nv_surface_plan *plan,
                            nv_surface_update *update);
void nv_surface_finish_locked(nv_surface_update *update, bool commit);

#endif
