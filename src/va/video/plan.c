#include "plan.h"

#include <errno.h>

/* Both callers must honour a destination already handed to a client.
 * A fresh surface can also reuse a compatible exportable reconstruction. */
static int plan_presentation(const nv_presentation_policy *policy,
                             const nv_surface *surface, nv_surface_plan *plan)
{
    *plan = (nv_surface_plan){0};
    if (surface->presentation) {
        const nv_surface_alloc *spec = &surface->presentation->spec;
        if (!spec->exportable || spec->layout.fourcc != surface->fourcc ||
            !nv_layout_covers(&spec->layout, surface->width, surface->height) ||
            !surface_allows_modifier(surface, spec->layout.modifier)) {
            return -ENOTSUP;
        }
        /* Export the VA surface extent even if the backing image is larger. */
        plan->presentation = *spec;
        plan->presentation.layout.width = surface->width;
        plan->presentation.layout.height = surface->height;
        return 0;
    }
    int rc = nv_presentation_default(policy, surface, &plan->presentation);
    if (rc) {
        return rc;
    }
    if (surface->decode && surface_spec_matches(&surface->decode->spec, &plan->presentation)) {
        plan->presentation_action = NV_STORAGE_SHARE;
    } else {
        plan->presentation_action = NV_STORAGE_ALLOCATE;
    }
    return 0;
}

int nv_surface_plan_export(const nv_presentation_policy *policy, const nv_surface *surface,
                           bool write, nv_surface_plan *plan)
{
    if (surface->decode_failed) {
        return -EIO;
    }
    if (write && !nv_presentation_writable(policy, surface)) {
        return -ENOTSUP;
    }
    int rc = plan_presentation(policy, surface, plan);
    if (rc) {
        return rc;
    }
    /* Until standalone conversion exists, never export blank storage for
     * a picture whose only copy is in a private reconstruction. */
    if (surface->decode && plan->presentation_action == NV_STORAGE_ALLOCATE) {
        return -ENOTSUP;
    }
    return 0;
}

int nv_surface_plan_decode(const nv_presentation_policy *policy, const nv_decoder *dec,
                           const nv_picture *pic, nv_surface_plan *plan)
{
    const nv_surface *target = pic->target;
    int rc = plan_presentation(policy, target, plan);
    if (rc) {
        return rc;
    }
    rc = dec->ops->plan(dec, pic, &plan->presentation, &plan->decode);
    if (rc) {
        return rc;
    }

    const nv_surface_alloc *reconstruction = &plan->decode.reconstruction;
    if (!nv_layout_covers(&reconstruction->layout, pic->coded.width, pic->coded.height) ||
        reconstruction->layout.fourcc != target->fourcc) {
        return -EINVAL;
    }
    bool shared = plan->presentation_action == NV_STORAGE_SHARE ||
                  (target->decode && target->decode == target->presentation);
    if (plan->decode.output == NV_OUTPUT_DIRECT) {
        if (!surface_spec_matches(&plan->presentation, reconstruction)) {
            return -EINVAL;
        }
        if (!shared) {
            plan->decode_action = NV_STORAGE_SHARE;
        }
    } else if (!target->decode || shared ||
               !surface_spec_matches(&target->decode->spec, reconstruction)) {
        plan->decode_action = NV_STORAGE_ALLOCATE;
    }

    if (pic->part == NV_SECOND_FIELD && (!target->decode || plan->decode_action != NV_STORAGE_KEEP)) {
        return -EINVAL;
    }

    for (unsigned i = 0; i < NV_MAX_REFERENCES; ++i) {
        const nv_surface *ref = pic->refs[i];
        if (ref && (!ref->decode ||
                    !nv_layout_covers(&ref->decode->spec.layout, pic->coded.width, pic->coded.height) ||
                    !dec->ops->reference_compatible(reconstruction, &ref->decode->spec))) {
            return -EINVAL;
        }
    }
    return 0;
}

int nv_surface_stage_locked(nv_surface *surface, const nv_surface_plan *plan,
                            nv_surface_update *update)
{
    *update = (nv_surface_update){
        .surface = surface,
        .presentation = surface->presentation,
        .decode = surface->decode,
    };
    if (plan->presentation_action == NV_STORAGE_ALLOCATE) {
        int rc = surface_storage_alloc(surface->dev, &plan->presentation, &update->presentation);
        if (rc) {
            return rc;
        }
    } else if (plan->presentation_action == NV_STORAGE_SHARE) {
        update->presentation = surface->decode;
        surface_storage_ref(update->presentation);
    }

    if (plan->decode_action == NV_STORAGE_ALLOCATE) {
        int rc = surface_storage_alloc(surface->dev, &plan->decode.reconstruction, &update->decode);
        if (rc) {
            nv_surface_finish_locked(update, false);
            return rc;
        }
    } else if (plan->decode_action == NV_STORAGE_SHARE) {
        update->decode = update->presentation;
        surface_storage_ref(update->decode);
    }
    return 0;
}

static void finish_slot(nv_surface_storage **slot, nv_surface_storage *next, bool commit)
{
    if (*slot == next) {
        return;
    }
    if (commit) {
        surface_storage_unref(*slot);
        *slot = next;
    } else {
        surface_storage_unref(next);
    }
}

void nv_surface_finish_locked(nv_surface_update *update, bool commit)
{
    nv_surface *surface = update->surface;
    if (commit && surface->decode != update->decode) {
        surface->writer_id = 0;
    }
    finish_slot(&surface->decode, update->decode, commit);
    finish_slot(&surface->presentation, update->presentation, commit);
}
