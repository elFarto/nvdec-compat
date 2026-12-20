#include "submit.h"

static nv_image_view image_view(const nv_surface_storage *storage)
{
    return (nv_image_view){
        .va = storage->objects[0].gpu.va,
        .size = storage->spec.layout.allocation_size,
        .layout = &storage->spec.layout,
    };
}

int nv_prepare_picture_locked(const nv_presentation_policy *policy, const nv_decoder *dec,
                              const nv_picture *pic, nv_bindings *bindings,
                              nv_surface_update *update)
{
    nv_surface_plan plan;
    int rc = nv_surface_plan_decode(policy, dec, pic, &plan);
    if (rc) {
        return rc;
    }
    rc = nv_surface_stage_locked(pic->target, &plan, update);
    if (rc) {
        return rc;
    }
    *bindings = (nv_bindings){
        .output = plan.decode.output,
        .target = image_view(update->decode),
    };
    if (plan.decode.output != NV_OUTPUT_DIRECT) {
        bindings->dst = image_view(update->presentation);
    }
    for (unsigned i = 0; i < NV_MAX_REFERENCES; ++i) {
        if (pic->refs[i]) {
            bindings->refs[i] = image_view(pic->refs[i]->decode);
        }
    }
    return 0;
}
