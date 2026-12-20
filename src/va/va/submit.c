#include "submit.h"

#include <drm_fourcc.h>

#include "driver.h"
#include "log.h"

/* Preserve reference slots for the backend, but lock each surface once. */
static unsigned lock_picture(const nv_picture *pic, nv_surface **locked)
{
    unsigned count = 0;
    for (unsigned i = 0; i <= NV_MAX_REFERENCES; ++i) {
        nv_surface *surface = i ? pic->refs[i - 1] : pic->target;
        if (!surface) {
            continue;
        }
        unsigned j = 0;
        while (j < count && (uintptr_t)locked[j] < (uintptr_t)surface) {
            ++j;
        }
        if (j < count && locked[j] == surface) {
            continue;
        }
        for (unsigned k = count++; k > j; --k) {
            locked[k] = locked[k - 1];
        }
        locked[j] = surface;
    }
    for (unsigned i = 0; i < count; ++i) {
        pthread_mutex_lock(&locked[i]->lock);
    }
    return count;
}

static VAStatus prepare_target(nv_va_context *ctx, const nv_picture *pic,
                               nv_bindings *bindings)
{
    nv_decoder *dec = &ctx->decoder;
    nv_surface *target = pic->target;
    nv_decode_requirements req;
    if (dec->ops->requirements(dec, pic, &req) || req.fourcc != DRM_FORMAT_NV12 ||
        target->fourcc != req.fourcc) {
        return VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT;
    }
    bool linear = req.output != NV_OUTPUT_DIRECT;
    if (linear) {
        if (!nv_va_linear_nv12(ctx->drv, target) ||
            (target->modifier_requested && target->modifier != DRM_FORMAT_MOD_LINEAR)) {
            return VA_STATUS_ERROR_UNIMPLEMENTED;
        }
    } else if (!nv_va_native_nv12(ctx->drv, target)) {
        return VA_STATUS_ERROR_UNIMPLEMENTED;
    }
    bindings->output = req.output;
    int rc = nv_va_ensure_nv12_locked(ctx->drv, target);
    if (!rc && linear) {
        enum nv_image_kind kind = req.output == NV_OUTPUT_MSPPP ?
                                  NV_IMAGE_MSPDEC_FIELDS : NV_IMAGE_BLOCK_LINEAR;
        nv_surface_alloc reconstruction = surface_private_nv12(
            &target->presentation->spec.layout, kind, pic->coded.height);
        rc = surface_ensure_decode_locked(target, &reconstruction);
    } else if (!rc) {
        if (target->presentation->spec.image_kind != NV_IMAGE_BLOCK_LINEAR) {
            return VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT;
        }
        rc = surface_ensure_decode_locked(target, &target->presentation->spec);
    }
    if (rc) {
        NV_LOG(NV_LOG_ERROR, "allocate surfaces: %s (%d)", rm_error_string(rc), rc);
        return VA_STATUS_ERROR_ALLOCATION_FAILED;
    }
    return VA_STATUS_SUCCESS;
}

static nv_image_view image_view(const nv_surface_storage *storage)
{
    return (nv_image_view){
        .va = storage->gpu.va,
        .size = storage->region.size,
        .layout = &storage->spec.layout,
    };
}

VAStatus nv_va_submit_picture(nv_va_context *ctx, const nv_picture *pic)
{
    nv_decoder *dec = &ctx->decoder;
    nv_surface *target = pic->target;
    const nv_decode_codec_caps *caps = &ctx->drv->profiles.hardware.codecs[ctx->config.desc.codec];
    if (pic->coded.width > caps->max_width || pic->coded.height > caps->max_height) {
        return VA_STATUS_ERROR_RESOLUTION_NOT_SUPPORTED;
    }
    if (dec->failed) {
        return VA_STATUS_ERROR_DECODING_ERROR;
    }
    nv_surface *locked[NV_MAX_REFERENCES + 1];
    unsigned count = lock_picture(pic, locked);
    nv_bindings bindings = {0};
    VAStatus status = prepare_target(ctx, pic, &bindings);
    if (status != VA_STATUS_SUCCESS) {
        goto done;
    }

    int rc = nv_decoder_start(dec);
    if (rc) {
        NV_LOG(NV_LOG_ERROR, "open %s: %s (%d)", dec->ops->name, rm_error_string(rc), rc);
        status = VA_STATUS_ERROR_OPERATION_FAILED;
        goto done;
    }

    bindings.target = image_view(target->decode);
    if (bindings.output != NV_OUTPUT_DIRECT) {
        bindings.dst = image_view(target->presentation);
    }
    for (unsigned i = 0; i < NV_MAX_REFERENCES; ++i) {
        const nv_surface *ref = pic->refs[i];
        if (!ref) {
            continue;
        }
        if (ref == target || !ref->decode || ref->decode_failed || ref->writer_id != ctx->id ||
            ref->coded_width != pic->coded.width || ref->coded_height != pic->coded.height ||
            ref->decode->spec.image_kind != target->decode->spec.image_kind ||
            !nv_layout_same_geometry(&ref->decode->spec.layout, bindings.target.layout) ||
            ref->decode->spec.layout.modifier != bindings.target.layout->modifier) {
            status = VA_STATUS_ERROR_INVALID_SURFACE;
            goto done;
        }
        bindings.refs[i] = image_view(ref->decode);
    }
    rc = dec->ops->decode(dec, pic, &bindings);
    if (rc) {
        NV_LOG(NV_LOG_ERROR, "decode %s: %s (%d)", dec->ops->name, rm_error_string(rc), rc);
        status = VA_STATUS_ERROR_DECODING_ERROR;
    } else {
        dec->coded = pic->coded;
    }
    if (!rc || dec->failed) {
        target->writer_id = ctx->id;
        target->coded_width = pic->coded.width;
        target->coded_height = pic->coded.height;
        target->decode_failed = rc != 0;
        ++target->generation;
    }
done:
    while (count) {
        pthread_mutex_unlock(&locked[--count]->lock);
    }
    return status;
}
