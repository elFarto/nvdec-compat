#include "plan.h"

#include <errno.h>

/* Both callers must honour a destination already handed to a client.
 * A fresh surface can also reuse a compatible exportable reconstruction. */
static nv_surface_storage *visible_image(const nv_surface *surface)
{
    return surface->display ? surface->display : surface->decode;
}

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
    nv_surface_storage *visible = visible_image(surface);
    if (visible && surface_spec_matches(&visible->spec, &plan->presentation)) {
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
    /* Writable export needs presentation storage separate from decode/display. */
    if (write) {
        return -ENOTSUP;
    }
    int rc = plan_presentation(policy, surface, plan);
    if (rc) {
        return rc;
    }
    /* Until standalone conversion exists, never export blank storage for
     * a picture whose only copy is in a private reconstruction. */
    if (visible_image(surface) && plan->presentation_action == NV_STORAGE_ALLOCATE) {
        return -ENOTSUP;
    }
    return 0;
}

/* Only the final image for this client surface may alias presentation.
 * An intermediate must be distinct even if its allocation spec matches. */
static int plan_slot(const nv_picture *pic, const nv_surface *surface,
                     const nv_surface_plan *plan, const nv_surface_storage *current,
                     const nv_surface_alloc *spec, bool direct, enum nv_storage_action *action)
{
    const nv_surface_storage *published = plan->presentation_action == NV_STORAGE_SHARE ?
                                          visible_image(surface) : surface->presentation;
    if (!spec->layout.fourcc) {
        *action = current ? NV_STORAGE_DROP : NV_STORAGE_KEEP;
    } else if (spec->layout.fourcc != surface->fourcc ||
               !nv_layout_covers(&spec->layout, pic->coded.width, pic->coded.height)) {
        return -EINVAL;
    } else if (direct) {
        if (!surface_spec_matches(&plan->presentation, spec)) {
            return -EINVAL;
        }
        *action = current && current == published ? NV_STORAGE_KEEP : NV_STORAGE_SHARE;
    } else if (!current || current == published || !surface_spec_matches(&current->spec, spec)) {
        *action = NV_STORAGE_ALLOCATE;
    }
    if (pic->part == NV_SECOND_FIELD && *action != NV_STORAGE_KEEP) {
        return -EINVAL;
    }
    return 0;
}

static int plan_outputs(const nv_picture *pic, const nv_surface *surface,
                        nv_surface_plan *plan, enum nv_output_op output)
{
    bool direct = output == NV_OUTPUT_DIRECT;
    bool display = plan->display.layout.fourcc != 0;
    int rc = plan_slot(pic, surface, plan, surface->decode, &plan->reconstruction,
                       direct && !display, &plan->decode_action);
    if (rc) {
        return rc;
    }
    return plan_slot(pic, surface, plan, surface->display, &plan->display,
                     direct && display, &plan->display_action);
}

int nv_surface_plan_decode(const nv_presentation_policy *policy, const nv_decoder *dec,
                           const nv_picture *pic, nv_picture_plan *plan)
{
    const nv_surface *target = pic->target, *display = pic->display_target;
    if (!target || target == display || (display && display->dev != target->dev)) {
        return -EINVAL;
    }
    int rc = plan_presentation(policy, target, &plan->target);
    if (rc) {
        return rc;
    }
    if (display) {
        rc = plan_presentation(policy, display, &plan->display_target);
        if (rc) {
            return rc;
        }
    }
    nv_decode_plan decode = {0};
    rc = dec->ops->plan(dec, pic, &plan->target.presentation,
                        display ? &plan->display_target.presentation : NULL, &decode);
    if (rc) {
        return rc;
    }
    if (!decode.reconstruction.layout.fourcc || (display && !decode.display.layout.fourcc)) {
        return -EINVAL;
    }
    plan->output = decode.output;
    plan->clean_output = decode.clean_output;
    plan->target.reconstruction = decode.reconstruction;
    if (display) {
        plan->display_target.display = decode.display;
        rc = plan_outputs(pic, display, &plan->display_target, decode.output);
        if (rc) {
            return rc;
        }
    } else {
        plan->target.display = decode.display;
    }
    rc = plan_outputs(pic, target, &plan->target, display ? decode.clean_output : decode.output);
    if (rc) {
        return rc;
    }
    for (unsigned i = 0; i < NV_MAX_REFERENCES; ++i) {
        const nv_surface *ref = pic->refs[i];
        if (ref && (ref == target || ref == display || !ref->decode ||
                    !nv_layout_covers(&ref->decode->spec.layout, pic->coded.width, pic->coded.height) ||
                    !dec->ops->reference_compatible(&decode.reconstruction, &ref->decode->spec))) {
            return -EINVAL;
        }
    }
    return 0;
}

static int stage_slot(rm_device *dev, enum nv_storage_action action, const nv_surface_alloc *spec,
                      nv_surface_storage *shared, nv_surface_storage **slot)
{
    switch (action) {
    case NV_STORAGE_KEEP:
        return 0;
    case NV_STORAGE_DROP:
        *slot = NULL;
        return 0;
    case NV_STORAGE_SHARE:
        if (!shared) {
            return -EINVAL;
        }
        surface_storage_ref(shared);
        *slot = shared;
        return 0;
    case NV_STORAGE_ALLOCATE:
        return surface_storage_alloc(dev, spec, slot);
    }
    return -EINVAL;
}

int nv_surface_stage_locked(nv_surface *surface, const nv_surface_plan *plan,
                            nv_surface_update *update)
{
    *update = (nv_surface_update){
        .surface = surface,
        .presentation = surface->presentation,
        .decode = surface->decode,
        .display = surface->display,
    };
    int rc = stage_slot(surface->dev, plan->presentation_action, &plan->presentation,
                        visible_image(surface), &update->presentation);
    if (!rc) {
        rc = stage_slot(surface->dev, plan->decode_action, &plan->reconstruction,
                        update->presentation, &update->decode);
    }
    if (!rc) {
        rc = stage_slot(surface->dev, plan->display_action, &plan->display,
                        update->presentation, &update->display);
    }
    if (rc) {
        nv_surface_finish_locked(update, false);
    }
    return rc;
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
    finish_slot(&surface->display, update->display, commit);
    finish_slot(&surface->presentation, update->presentation, commit);
}
