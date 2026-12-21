#include "submit.h"

#include <errno.h>

#include "driver.h"
#include "log.h"
#include "video/submit.h"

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
    VAStatus status = VA_STATUS_SUCCESS;
    /* A second field continues the previous submission in place. */
    if (pic->part == NV_SECOND_FIELD &&
        (!target->first_field || target->writer_id != ctx->id ||
         target->writer_sequence != dec->sequence || target->decode_failed ||
         target->coded_width != pic->coded.width || target->coded_height != pic->coded.height)) {
        status = VA_STATUS_ERROR_INVALID_SURFACE;
        goto done;
    }
    for (unsigned i = 0; i < NV_MAX_REFERENCES; ++i) {
        const nv_surface *ref = pic->refs[i];
        if (ref && (ref == target || ref->first_field || ref->decode_failed || ref->writer_id != ctx->id ||
                    ref->coded_width != pic->coded.width || ref->coded_height != pic->coded.height)) {
            status = VA_STATUS_ERROR_INVALID_SURFACE;
            goto done;
        }
    }

    nv_bindings bindings;
    nv_surface_update update;
    int rc = nv_prepare_picture_locked(&ctx->drv->presentation, dec, pic, &bindings, &update);
    if (rc) {
        NV_LOG(NV_LOG_ERROR, "prepare %s: %s (%d)", dec->ops->name, rm_error_string(rc), rc);
        status = rc == -ENOTSUP ? VA_STATUS_ERROR_UNIMPLEMENTED :
                 rc == -EINVAL ? VA_STATUS_ERROR_INVALID_SURFACE :
                                 VA_STATUS_ERROR_ALLOCATION_FAILED;
        goto done;
    }
    rc = nv_decoder_start(dec);
    if (rc) {
        nv_surface_finish_locked(&update, false);
        NV_LOG(NV_LOG_ERROR, "open %s: %s (%d)", dec->ops->name, rm_error_string(rc), rc);
        status = VA_STATUS_ERROR_OPERATION_FAILED;
        goto done;
    }

    uint32_t sequence = dec->sequence;
    rc = dec->ops->decode(dec, pic, &bindings);
    nv_surface_finish_locked(&update, !rc);
    if (rc) {
        NV_LOG(NV_LOG_ERROR, "decode %s: %s (%d)", dec->ops->name, rm_error_string(rc), rc);
        status = VA_STATUS_ERROR_DECODING_ERROR;
    } else {
        dec->coded = pic->coded;
    }
    /* Firmware can report a bad picture after the engine completed.
     * A reused target may already have been overwritten in that case. */
    if (!rc || dec->failed || dec->sequence != sequence) {
        target->writer_id = ctx->id;
        target->writer_sequence = dec->sequence;
        target->first_field = pic->part == NV_FIRST_FIELD;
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
