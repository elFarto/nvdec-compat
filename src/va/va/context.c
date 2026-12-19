#include "context.h"

#include <stdlib.h>

#include "decode/mpeg2.h"
#include "driver.h"
#include "log.h"

static void release_picture(nv_va_context *ctx, bool submitted)
{
    nv_picture *pic = ctx->picture;
    if (!pic) {
        return;
    }
    ctx->codec->release(ctx, submitted);
    surface_unref(pic->target);
    free(pic->stream.data);
    free(pic->stream.offsets);
    free(pic);
    ctx->picture = NULL;
}

void nv_va_context_free(void *object)
{
    nv_va_context *ctx = object;
    nv_decoder_close(&ctx->decoder);
    release_picture(ctx, false);
    free(ctx->state);
    pthread_mutex_destroy(&ctx->lock);
    free(ctx);
}

/* Pin before taking the context lock. Never wait for a submission under
 * the driver lock, which also protects the buffer pool. */
static nv_va_context *context_lock(nv_driver *drv, VAContextID id)
{
    pthread_mutex_lock(&drv->lock);
    nv_va_context *ctx = nv_va_pool_get(&drv->contexts, id);
    if (ctx) {
        ++ctx->refs;
    }
    pthread_mutex_unlock(&drv->lock);
    if (ctx) {
        pthread_mutex_lock(&ctx->lock);
    }
    return ctx;
}

static void context_unref(nv_va_context *ctx)
{
    nv_driver *drv = ctx->drv;
    pthread_mutex_lock(&drv->lock);
    bool last = --ctx->refs == 0;
    pthread_mutex_unlock(&drv->lock);
    if (last) {
        nv_va_context_free(ctx);
    }
}

static void context_unlock(nv_va_context *ctx)
{
    pthread_mutex_unlock(&ctx->lock);
    context_unref(ctx);
}

VAStatus nv_va_context_pool_create(nv_driver *drv, VAConfigID config_id,
                                   uint32_t width, uint32_t height, int flag,
                                   VAContextID *context)
{
    nv_va_config config;
    VAStatus status = nv_va_config_pool_get(drv, config_id, &config);
    if (status != VA_STATUS_SUCCESS) {
        return status;
    }
    const nv_decode_codec_caps *caps =
        &drv->decode_caps.codecs[config.desc.codec];
    if (width > caps->max_width || height > caps->max_height) {
        return VA_STATUS_ERROR_RESOLUTION_NOT_SUPPORTED;
    }

    nv_va_context *obj = calloc(1, sizeof *obj);
    if (!obj) {
        return VA_STATUS_ERROR_ALLOCATION_FAILED;
    }
    if (pthread_mutex_init(&obj->lock, NULL)) {
        free(obj);
        return VA_STATUS_ERROR_ALLOCATION_FAILED;
    }
    obj->drv = drv;
    obj->refs = 1;
    if (config.desc.codec == NV_DECODE_CODEC_MPEG2) {
        obj->codec = &nv_va_mpeg2_ops;
        if (drv->rm->profile.decoder && !drv->rm->profile.reconstruction_class) {
            obj->submit = nv_va_mpeg2_submit;
        }
        obj->state = calloc(1, obj->codec->state_size);
        if (!obj->state) {
            nv_va_context_free(obj);
            return VA_STATUS_ERROR_ALLOCATION_FAILED;
        }
    }
    obj->config = config;
    obj->width = width;
    obj->height = height;
    obj->flags = flag;

    pthread_mutex_lock(&drv->lock);
    status = nv_va_pool_insert(&drv->contexts, obj, context);
    if (status == VA_STATUS_SUCCESS) {
        obj->id = *context;
    }
    pthread_mutex_unlock(&drv->lock);
    if (status != VA_STATUS_SUCCESS) {
        nv_va_context_free(obj);
    }
    return status;
}

VAStatus nv_va_context_pool_destroy(nv_driver *drv, VAContextID context)
{
    pthread_mutex_lock(&drv->lock);
    nv_va_context *obj = nv_va_pool_remove(&drv->contexts, context);
    pthread_mutex_unlock(&drv->lock);
    if (!obj) {
        return VA_STATUS_ERROR_INVALID_CONTEXT;
    }
    context_unref(obj);
    return VA_STATUS_SUCCESS;
}

VAStatus nv_va_context_begin(nv_driver *drv, VAContextID id, VASurfaceID target)
{
    nv_va_context *ctx = context_lock(drv, id);
    if (!ctx) {
        return VA_STATUS_ERROR_INVALID_CONTEXT;
    }
    VAStatus status = VA_STATUS_SUCCESS;
    if (!ctx->codec) {
        status = VA_STATUS_ERROR_UNIMPLEMENTED;
    } else if (ctx->picture) {
        status = VA_STATUS_ERROR_OPERATION_FAILED;
    } else {
        ctx->picture = calloc(1, ctx->codec->picture_size);
        if (!ctx->picture) {
            status = VA_STATUS_ERROR_ALLOCATION_FAILED;
        } else {
            ctx->picture->target = nv_va_surface_pool_get(&drv->surfaces, target);
            status = ctx->picture->target ? ctx->codec->begin(ctx) :
                                           VA_STATUS_ERROR_INVALID_SURFACE;
            if (status != VA_STATUS_SUCCESS) {
                release_picture(ctx, false);
            }
        }
    }
    context_unlock(ctx);
    return status;
}

VAStatus nv_va_context_render(nv_driver *drv, VAContextID id,
                              const VABufferID *buffers, uint32_t count)
{
    nv_va_context *ctx = context_lock(drv, id);
    if (!ctx) {
        return VA_STATUS_ERROR_INVALID_CONTEXT;
    }
    if (!ctx->picture) {
        context_unlock(ctx);
        return VA_STATUS_ERROR_OPERATION_FAILED;
    }

    VAStatus status = VA_STATUS_SUCCESS;
    for (uint32_t i = 0; i < count; ++i) {
        pthread_mutex_lock(&drv->lock);
        const nv_va_buffer *buffer = nv_va_pool_get(&drv->buffers, buffers[i]);
        if (!buffer || buffer->context != id || buffer->maps || !buffer->count) {
            status = VA_STATUS_ERROR_INVALID_BUFFER;
        } else {
            status = ctx->codec->process_buffer(ctx, buffer);
        }
        pthread_mutex_unlock(&drv->lock);
        if (status != VA_STATUS_SUCCESS) {
            release_picture(ctx, false);
            break;
        }
    }
    context_unlock(ctx);
    return status;
}

VAStatus nv_va_context_end(nv_driver *drv, VAContextID id)
{
    nv_va_context *ctx = context_lock(drv, id);
    if (!ctx) {
        return VA_STATUS_ERROR_INVALID_CONTEXT;
    }
    if (!ctx->picture) {
        context_unlock(ctx);
        return VA_STATUS_ERROR_OPERATION_FAILED;
    }

    VAStatus status = ctx->codec->finish(ctx);
    if (status == VA_STATUS_SUCCESS) {
        nv_dimensions previous = ctx->decoder.coded;
        ctx->decoder.coded = ctx->picture->coded;
        NV_LOG(NV_LOG_DEBUG, "assembled %ux%u picture: %zu slices, %zu stream bytes",
               ctx->decoder.coded.width, ctx->decoder.coded.height,
               ctx->picture->stream.count, ctx->picture->stream.size);
        status = ctx->submit ? ctx->submit(ctx, ctx->picture) :
                               VA_STATUS_ERROR_UNIMPLEMENTED;
        if (status != VA_STATUS_SUCCESS) {
            ctx->decoder.coded = previous;
        }
    }
    release_picture(ctx, status == VA_STATUS_SUCCESS);
    context_unlock(ctx);
    return status;
}
