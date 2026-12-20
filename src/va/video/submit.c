#include "submit.h"

#include <errno.h>

static nv_image_view image_view(const nv_surface_storage *storage)
{
    return (nv_image_view){
        .va = storage->gpu.va,
        .size = storage->region.size,
        .layout = &storage->spec.layout,
    };
}

int nv_prepare_picture_locked(const nv_presentation_policy *policy, const nv_decoder *dec,
                              const nv_picture *pic, nv_bindings *bindings)
{
    nv_surface *target = pic->target;
    nv_surface_alloc candidate;
    const nv_surface_alloc *dst;
    if (target->presentation) {
        dst = &target->presentation->spec;
    } else {
        int rc = nv_presentation_default(policy, target, &candidate);
        if (rc) {
            return rc;
        }
        dst = &candidate;
    }

    nv_decode_plan plan;
    int rc = dec->ops->plan(dec, pic, dst, &plan);
    if (rc) {
        return rc;
    }
    /* Check prediction slots before allocating or replacing any storage. */
    *bindings = (nv_bindings){ .output = plan.output };
    for (unsigned i = 0; i < NV_MAX_REFERENCES; ++i) {
        const nv_surface *ref = pic->refs[i];
        if (!ref) {
            continue;
        }
        if (!ref->decode || !dec->ops->reference_compatible(&plan.reconstruction,
                                                            &ref->decode->spec)) {
            return -EINVAL;
        }
        bindings->refs[i] = image_view(ref->decode);
    }

    rc = surface_ensure_presentation_locked(target, dst);
    if (!rc) {
        rc = surface_ensure_decode_locked(target, &plan.reconstruction);
    }
    if (rc) {
        return rc;
    }
    if ((plan.output == NV_OUTPUT_DIRECT) != (target->decode == target->presentation)) {
        return -EINVAL;
    }
    bindings->target = image_view(target->decode);
    if (plan.output != NV_OUTPUT_DIRECT) {
        bindings->dst = image_view(target->presentation);
    }
    return 0;
}
