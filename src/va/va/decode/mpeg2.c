#include "mpeg2.h"

#include <limits.h>
#include <stdlib.h>
#include <string.h>

#include <drm_fourcc.h>

#include "bitstream.h"
#include "driver.h"
#include "log.h"
#include "nvdec/mpeg2_nvdec.h"
#include "nvdec/mpeg2_kepler.h"

enum { MPEG2_I = 1, MPEG2_P, MPEG2_B, MPEG2_FRAME = 3 };

typedef struct mpeg2_state {
    bool initialised;
    uint8_t intra[64], non_intra[64];
} mpeg2_state;

typedef struct mpeg2_picture {
    nv_picture_mpeg2 hw;
    VASliceParameterBufferMPEG2 *slices;
    size_t count;
    bool have_params;
} mpeg2_picture;

static const uint8_t default_intra[64] = {
     8, 16, 19, 22, 26, 27, 29, 34,
    16, 16, 22, 24, 27, 29, 34, 37,
    19, 22, 26, 27, 29, 34, 34, 38,
    22, 22, 26, 27, 29, 34, 37, 40,
    22, 26, 27, 29, 32, 35, 40, 48,
    26, 27, 29, 32, 35, 40, 48, 58,
    26, 27, 29, 34, 38, 46, 56, 69,
    27, 29, 35, 38, 46, 56, 69, 83,
};

static void raster_order(uint8_t dst[64], const uint8_t src[64])
{
    static const uint8_t zigzag[64] = {
         0,  1,  8, 16,  9,  2,  3, 10,
        17, 24, 32, 25, 18, 11,  4,  5,
        12, 19, 26, 33, 40, 48, 41, 34,
        27, 20, 13,  6,  7, 14, 21, 28,
        35, 42, 49, 56, 57, 50, 43, 36,
        29, 22, 15, 23, 30, 37, 44, 51,
        58, 59, 52, 45, 38, 31, 39, 46,
        53, 60, 61, 54, 47, 55, 62, 63,
    };
    for (unsigned i = 0; i < 64; ++i) {
        dst[zigzag[i]] = src[i];
    }
}

static VAStatus begin(nv_va_context *ctx)
{
    nv_surface *target = ctx->picture->target;
    if (target->fourcc != DRM_FORMAT_NV12) {
        return VA_STATUS_ERROR_INVALID_SURFACE;
    }

    const mpeg2_state *state = ctx->state;
    nv_picture_mpeg2 *pic = (nv_picture_mpeg2 *)ctx->picture;
    if (state->initialised) {
        memcpy(pic->setup.quant_mat_8x8intra, state->intra, 64);
        memcpy(pic->setup.quant_mat_8x8nonintra, state->non_intra, 64);
    } else {
        memcpy(pic->setup.quant_mat_8x8intra, default_intra, 64);
        memset(pic->setup.quant_mat_8x8nonintra, 16, 64);
    }
    return VA_STATUS_SUCCESS;
}

static VAStatus matrices(nvdec_mpeg2_pic_s *p, const VAIQMatrixBufferMPEG2 *iq)
{
    if (iq->load_intra_quantiser_matrix) {
        raster_order(p->quant_mat_8x8intra, iq->intra_quantiser_matrix);
    }
    if (iq->load_non_intra_quantiser_matrix) {
        raster_order(p->quant_mat_8x8nonintra, iq->non_intra_quantiser_matrix);
    }
    /* The 4:2:0 descriptor has no separate chroma matrices. */
    uint8_t chroma[64];
    if (iq->load_chroma_intra_quantiser_matrix) {
        raster_order(chroma, iq->chroma_intra_quantiser_matrix);
        if (memcmp(chroma, p->quant_mat_8x8intra, 64)) {
            return VA_STATUS_ERROR_UNIMPLEMENTED;
        }
    }
    if (iq->load_chroma_non_intra_quantiser_matrix) {
        raster_order(chroma, iq->chroma_non_intra_quantiser_matrix);
        if (memcmp(chroma, p->quant_mat_8x8nonintra, 64)) {
            return VA_STATUS_ERROR_UNIMPLEMENTED;
        }
    }
    return VA_STATUS_SUCCESS;
}

static nv_surface *reference(nv_va_context *ctx, VASurfaceID id)
{
    nv_surface *ref = nv_va_surface_pool_get(&ctx->drv->surfaces, id);
    if (!ref || ref == ctx->picture->target || ref->fourcc != DRM_FORMAT_NV12 ||
        ref->width < ctx->picture->coded.width ||
        ref->height < ctx->picture->coded.height) {
        surface_unref(ref);
        return NULL;
    }
    return ref;
}

static VAStatus parameters(nv_va_context *ctx,
                           const VAPictureParameterBufferMPEG2 *params)
{
    mpeg2_picture *pic = (mpeg2_picture *)ctx->picture;
    if (pic->have_params || !params->horizontal_size || !params->vertical_size ||
        params->horizontal_size > ctx->width || params->vertical_size > ctx->height ||
        params->horizontal_size > INT16_MAX || params->vertical_size > INT16_MAX ||
        params->picture_coding_type < MPEG2_I || params->picture_coding_type > MPEG2_B) {
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }
    const typeof(params->picture_coding_extension.bits) ext =
        params->picture_coding_extension.bits;
    if (ext.picture_structure != MPEG2_FRAME || !ext.progressive_frame) {
        return VA_STATUS_ERROR_UNIMPLEMENTED;
    }

    nv_dimensions coded = { params->horizontal_size, params->vertical_size };
    const nv_surface *target = ctx->picture->target;
    if (coded.width > target->width || coded.height > target->height) {
        return VA_STATUS_ERROR_INVALID_SURFACE;
    }
    ctx->picture->coded = coded;

    nvdec_mpeg2_pic_s *p = &pic->hw.setup;
    p->FrameWidth = coded.width;
    p->FrameHeight = coded.height;
    p->picture_coding_type = params->picture_coding_type;
    p->picture_structure = ext.picture_structure;
    p->intra_dc_precision = ext.intra_dc_precision;
    p->top_field_first = ext.top_field_first;
    p->frame_pred_frame_dct = ext.frame_pred_frame_dct;
    p->concealment_motion_vectors = ext.concealment_motion_vectors;
    p->q_scale_type = ext.q_scale_type;
    p->intra_vlc_format = ext.intra_vlc_format;
    p->alternate_scan = ext.alternate_scan;
    for (unsigned i = 0; i < 4; ++i) {
        p->f_code[i] = ((uint32_t)params->f_code >> (12 - 4 * i)) & 15;
    }

    if (p->picture_coding_type != MPEG2_I) {
        pic->hw.forward = reference(ctx, params->forward_reference_picture);
        if (!pic->hw.forward) {
            return VA_STATUS_ERROR_INVALID_SURFACE;
        }
    }
    if (p->picture_coding_type == MPEG2_B) {
        pic->hw.backward = reference(ctx, params->backward_reference_picture);
        if (!pic->hw.backward) {
            return VA_STATUS_ERROR_INVALID_SURFACE;
        }
    }
    pic->have_params = true;
    return VA_STATUS_SUCCESS;
}

static VAStatus slice_data(mpeg2_picture *pic, const uint8_t *bytes, size_t size)
{
    if (!pic->count) {
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }
    for (size_t i = 0; i < pic->count; ++i) {
        const VASliceParameterBufferMPEG2 *slice = &pic->slices[i];
        size_t offset = slice->slice_data_offset;
        if (offset > size || slice->slice_data_size > size - offset) {
            return VA_STATUS_ERROR_INVALID_PARAMETER;
        }
        VAStatus status = nv_va_bitstream_slice(&pic->hw.base.stream,
                                                bytes + offset,
                                                slice->slice_data_size,
                                                slice->slice_data_flag);
        if (status != VA_STATUS_SUCCESS) {
            return status;
        }
    }
    pic->count = 0;
    return VA_STATUS_SUCCESS;
}

static VAStatus process_buffer(nv_va_context *ctx, const nv_va_buffer *buffer)
{
    mpeg2_picture *pic = (mpeg2_picture *)ctx->picture;
    switch (buffer->type) {
    case VAPictureParameterBufferType:
        if (buffer->count != 1 || buffer->size != sizeof(VAPictureParameterBufferMPEG2)) {
            return VA_STATUS_ERROR_INVALID_BUFFER;
        }
        return parameters(ctx, buffer->data);
    case VAIQMatrixBufferType:
        if (buffer->count != 1 || buffer->size != sizeof(VAIQMatrixBufferMPEG2)) {
            return VA_STATUS_ERROR_INVALID_BUFFER;
        }
        return matrices(&pic->hw.setup, buffer->data);
    case VASliceParameterBufferType: {
        if (buffer->size != sizeof *pic->slices ||
            buffer->count > SIZE_MAX / sizeof *pic->slices - pic->count) {
            return VA_STATUS_ERROR_INVALID_BUFFER;
        }
        size_t count = pic->count + buffer->count;
        void *slices = realloc(pic->slices, count * sizeof *pic->slices);
        if (!slices) {
            return VA_STATUS_ERROR_ALLOCATION_FAILED;
        }
        pic->slices = slices;
        memcpy(pic->slices + pic->count, buffer->data,
               (size_t)buffer->size * buffer->count);
        pic->count = count;
        return VA_STATUS_SUCCESS;
    }
    case VASliceDataBufferType:
        return slice_data(pic, buffer->data, (size_t)buffer->size * buffer->count);
    default:
        return VA_STATUS_ERROR_UNSUPPORTED_BUFFERTYPE;
    }
}

static VAStatus finish(nv_va_context *ctx)
{
    static const uint8_t eos[16] = { 0, 0, 1, 0xb7, 0, 0, 0, 0,
                                     0, 0, 1, 0xb7, 0, 0, 0, 0 };
    mpeg2_picture *pic = (mpeg2_picture *)ctx->picture;
    if (!pic->have_params || pic->count) {
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }
    nv_bitstream *stream = &pic->hw.base.stream;
    VAStatus status = nv_va_bitstream_finish(stream, eos, sizeof eos);
    if (status != VA_STATUS_SUCCESS) {
        return status;
    }
    /* Check only complete slices. A fragment can split the start code. */
    for (size_t i = 0; i < stream->count; ++i) {
        const uint8_t *s = stream->data + stream->offsets[i];
        if (stream->offsets[i + 1] - stream->offsets[i] <= 4 ||
            s[0] || s[1] || s[2] != 1 || !s[3] || s[3] > 0xaf) {
            return VA_STATUS_ERROR_INVALID_PARAMETER;
        }
    }
    pic->hw.setup.slice_count = stream->count;
    pic->hw.setup.stream_len = stream->size;
    return VA_STATUS_SUCCESS;
}

static void release(nv_va_context *ctx, bool submitted)
{
    mpeg2_picture *pic = (mpeg2_picture *)ctx->picture;
    if (submitted) {
        mpeg2_state *state = ctx->state;
        memcpy(state->intra, pic->hw.setup.quant_mat_8x8intra, 64);
        memcpy(state->non_intra, pic->hw.setup.quant_mat_8x8nonintra, 64);
        state->initialised = true;
    }
    surface_unref(pic->hw.forward);
    surface_unref(pic->hw.backward);
    free(pic->slices);
}

const nv_va_codec_ops nv_va_mpeg2_ops = {
    .state_size = sizeof(mpeg2_state),
    .picture_size = sizeof(mpeg2_picture),
    .begin = begin,
    .process_buffer = process_buffer,
    .finish = finish,
    .release = release,
};

VAStatus nv_va_mpeg2_surface_attributes(nv_driver *drv, VASurfaceAttrib *attrs,
                                        unsigned *count)
{
    const nv_decode_codec_caps *caps =
        &drv->decode_caps.codecs[NV_DECODE_CODEC_MPEG2];
    const VASurfaceAttrib supported[] = {
        { VASurfaceAttribPixelFormat,
          VA_SURFACE_ATTRIB_GETTABLE | VA_SURFACE_ATTRIB_SETTABLE,
          { VAGenericValueTypeInteger, { .i = VA_FOURCC_NV12 } } },
        { VASurfaceAttribMaxWidth, VA_SURFACE_ATTRIB_GETTABLE,
          { VAGenericValueTypeInteger, { .i = caps->max_width } } },
        { VASurfaceAttribMaxHeight, VA_SURFACE_ATTRIB_GETTABLE,
          { VAGenericValueTypeInteger, { .i = caps->max_height } } },
    };
    unsigned required = sizeof supported / sizeof *supported;
    if (attrs && *count < required) {
        *count = required;
        return VA_STATUS_ERROR_MAX_NUM_EXCEEDED;
    }
    if (attrs) {
        memcpy(attrs, supported, sizeof supported);
    }
    *count = required;
    return VA_STATUS_SUCCESS;
}

/* Acquire the unique surfaces in address order across contexts. */
static unsigned lock_picture(const nv_picture_mpeg2 *pic, nv_surface **locked)
{
    nv_surface *items[] = {pic->base.target, pic->forward, pic->backward};
    unsigned count = 0;
    for (unsigned i = 0; i < 3; ++i) {
        nv_surface *surface = items[i];
        if (!surface || (i == 2 && surface == pic->forward)) {
            continue;
        }
        unsigned j = count++;
        while (j && (uintptr_t)locked[j - 1] > (uintptr_t)surface) {
            locked[j] = locked[j - 1];
            --j;
        }
        locked[j] = surface;
    }
    for (unsigned i = 0; i < count; ++i) {
        pthread_mutex_lock(&locked[i]->lock);
    }
    return count;
}

VAStatus nv_va_mpeg2_submit(nv_va_context *ctx, const nv_picture *picture)
{
    nv_decoder *dec = &ctx->decoder;
    nv_surface *target = picture->target;
    bool kepler = ctx->drv->rm->profile.kind == RM_PROFILE_KEPLER;
    bool linear = nv_va_linear_nv12(ctx->drv, target);
    if (linear) {
        if (target->modifier_requested && target->modifier != DRM_FORMAT_MOD_LINEAR) {
            return VA_STATUS_ERROR_UNIMPLEMENTED;
        }
        if (kepler && (dec->coded.width > KEPLER_MPEG2_MAX_WIDTH ||
                       dec->coded.height > KEPLER_MPEG2_MAX_HEIGHT)) {
            return VA_STATUS_ERROR_RESOLUTION_NOT_SUPPORTED;
        }
    } else if (!nv_va_native_nv12(ctx->drv, target)) {
        return VA_STATUS_ERROR_UNIMPLEMENTED;
    }
    if (dec->failed) {
        return VA_STATUS_ERROR_DECODING_ERROR;
    }
    if (!dec->channel) {
        int rc = kepler ? nv_mpeg2_kepler_open(dec, ctx->drv->rm) :
                          nv_mpeg2_nvdec_open(dec, ctx->drv->rm);
        if (rc) {
            NV_LOG(NV_LOG_ERROR, "open MPEG-2 decoder: %s (%d)", rm_error_string(rc), rc);
            nv_decoder_close(dec);
            return VA_STATUS_ERROR_OPERATION_FAILED;
        }
    }

    const rm_region *region;
    nv_layout layout;
    int rc = nv_va_ensure_nv12(ctx->drv, target, &layout, &region);
    if (!rc && linear) {
        rc = nv_va_ensure_private_nv12(target, &layout);
    }
    if (rc) {
        NV_LOG(NV_LOG_ERROR, "allocate MPEG-2 surfaces: %s (%d)", rm_error_string(rc), rc);
        return VA_STATUS_ERROR_ALLOCATION_FAILED;
    }
    const nv_picture_mpeg2 *pic = (const nv_picture_mpeg2 *)picture;
    nv_surface *locked[3];
    unsigned count = lock_picture(pic, locked);
    VAStatus status = VA_STATUS_SUCCESS;
    for (unsigned i = 0; i < count; ++i) {
        nv_surface *ref = locked[i];
        if (ref != target &&
            (!ref->decode || ref->decode_failed || ref->writer_id != ctx->id ||
             ref->coded_width != dec->coded.width || ref->coded_height != dec->coded.height ||
             ref->width != target->width || ref->height != target->height)) {
            status = VA_STATUS_ERROR_INVALID_SURFACE;
            goto done;
        }
    }
    rc = kepler ? nv_mpeg2_kepler_decode(dec, pic, &layout) :
                  nv_mpeg2_nvdec_decode(dec, pic, &layout);
    if (rc) {
        NV_LOG(NV_LOG_ERROR, "decode MPEG-2 picture: %s (%d)", rm_error_string(rc), rc);
        status = VA_STATUS_ERROR_DECODING_ERROR;
    }
    if (!rc || dec->failed) {
        target->writer_id = ctx->id;
        target->coded_width = picture->coded.width;
        target->coded_height = picture->coded.height;
        target->decode_failed = rc != 0;
        ++target->generation;
    }
done:
    while (count) {
        pthread_mutex_unlock(&locked[--count]->lock);
    }
    return status;
}
