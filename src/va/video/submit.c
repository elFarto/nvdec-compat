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
                              nv_picture_update *update)
{
    nv_picture_plan plan;
    int rc = nv_surface_plan_decode(policy, dec, pic, &plan);
    if (rc) {
        return rc;
    }
    *update = (nv_picture_update){0};
    rc = nv_surface_stage_locked(pic->target, &plan.target, &update->target);
    if (rc) {
        return rc;
    }
    nv_surface_update *visible = &update->target;
    if (pic->display_target) {
        visible = &update->display_target;
        rc = nv_surface_stage_locked(pic->display_target, &plan.display_target, visible);
        if (rc) {
            nv_surface_finish_locked(&update->target, false);
            return rc;
        }
    }
    *bindings = (nv_bindings){
        .output = plan.output,
        .clean_output = plan.clean_output,
        .target = image_view(update->target.decode),
        .presentation = image_view(visible->presentation),
    };
    if (visible->display) {
        bindings->display = image_view(visible->display);
    }
    if (pic->display_target) {
        bindings->clean_presentation = image_view(update->target.presentation);
    }
    for (unsigned i = 0; i < NV_MAX_REFERENCES; ++i) {
        if (pic->refs[i]) {
            bindings->refs[i] = image_view(pic->refs[i]->decode);
        }
    }
    return 0;
}

void nv_finish_picture_locked(nv_picture_update *update, bool commit)
{
    nv_surface_finish_locked(&update->target, commit);
    if (update->display_target.surface) {
        nv_surface_finish_locked(&update->display_target, commit);
    }
}
