#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <drm_fourcc.h>
#include <va/va_drmcommon.h>

#include "buffer.h"
#include "context.h"
#include "rm/video_classes.h"
#include "driver.h"
#include "quarantine.h"
#include "submit.h"

#define CHECK(cond)                                                        \
    do {                                                                   \
        if (!(cond)) {                                                     \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            exit(EXIT_FAILURE);                                            \
        }                                                                  \
    } while (0)

static uint8_t probe_expected;
static unsigned probe_calls;

static VAStatus probe_begin(nv_va_context *ctx)
{
    (void)ctx;
    return VA_STATUS_SUCCESS;
}

static VAStatus probe_process(nv_va_context *ctx, const nv_va_buffer *buffer)
{
    /* The parser must run without the driver lock, but with the buffer lock. */
    if (pthread_mutex_trylock(&ctx->drv->lock) != 0) {
        return VA_STATUS_ERROR_OPERATION_FAILED;
    }
    pthread_mutex_unlock(&ctx->drv->lock);
    if (pthread_mutex_trylock((pthread_mutex_t *)&buffer->lock) == 0) {
        pthread_mutex_unlock((pthread_mutex_t *)&buffer->lock);
        return VA_STATUS_ERROR_OPERATION_FAILED;
    }
    if (!buffer->data || ((const uint8_t *)buffer->data)[0] != probe_expected) {
        return VA_STATUS_ERROR_INVALID_BUFFER;
    }
    ++probe_calls;
    return VA_STATUS_SUCCESS;
}

static VAStatus probe_finish(nv_va_context *ctx)
{
    (void)ctx;
    return VA_STATUS_ERROR_INVALID_PARAMETER;
}

static void probe_release(nv_va_context *ctx, bool submitted)
{
    (void)ctx;
    (void)submitted;
}

static const nv_va_codec_ops probe_codec = {
    .picture_size = sizeof(nv_picture),
    .begin = probe_begin,
    .process_buffer = probe_process,
    .finish = probe_finish,
    .release = probe_release,
};

static void check_buffers(VADriverContextP ctx, VAContextID context)
{
    const struct VADriverVTable *vt = ctx->vtable;
    VABufferID ids[65];
    uint32_t data[] = {11, 22, 33};
    CHECK(vt->vaCreateBuffer(ctx, context, VAEncCodedBufferType, 4, 1,
                             NULL, ids) ==
          VA_STATUS_ERROR_UNSUPPORTED_BUFFERTYPE);
    CHECK(vt->vaCreateBuffer(ctx, context, VASliceDataBufferType, 0, 1,
                             NULL, ids) == VA_STATUS_ERROR_INVALID_PARAMETER);
    CHECK(vt->vaCreateBuffer(ctx, context, VASliceParameterBufferType, 4, 3,
                             data, ids) == VA_STATUS_SUCCESS);
    data[0] = 99;
    void *ptr, *again;
    CHECK(vt->vaMapBuffer(ctx, ids[0], &ptr) == VA_STATUS_SUCCESS);
    for (size_t i = 1; i < sizeof ids / sizeof *ids; ++i) {
        CHECK(vt->vaCreateBuffer(ctx, context, VASliceDataBufferType, 1, 16,
                                 NULL, &ids[i]) == VA_STATUS_SUCCESS);
    }
    CHECK(((uint32_t *)ptr)[0] == 11 && ((uint32_t *)ptr)[2] == 33);
    CHECK(vt->vaMapBuffer2(ctx, ids[0], &again, VA_MAPBUFFER_FLAG_READ) ==
          VA_STATUS_SUCCESS);
    CHECK(ptr == again);
    CHECK(vt->vaUnmapBuffer(ctx, ids[0]) == VA_STATUS_SUCCESS);
    CHECK(vt->vaDestroyBuffer(ctx, ids[0]) == VA_STATUS_ERROR_OPERATION_FAILED);
    CHECK(vt->vaUnmapBuffer(ctx, ids[0]) == VA_STATUS_SUCCESS);
    CHECK(vt->vaUnmapBuffer(ctx, ids[0]) == VA_STATUS_ERROR_INVALID_BUFFER);
    CHECK(vt->vaBufferSetNumElements(ctx, ids[0], 2) == VA_STATUS_SUCCESS);
    CHECK(vt->vaBufferSetNumElements(ctx, ids[0], 4) ==
          VA_STATUS_ERROR_INVALID_PARAMETER);
    VABufferType type;
    unsigned int size, count;
    CHECK(vt->vaBufferInfo(ctx, ids[0], &type, &size, &count) ==
          VA_STATUS_SUCCESS);
    CHECK(type == VASliceParameterBufferType && size == 4 && count == 2);
    CHECK(vt->vaBufferSetNumElements(ctx, ids[0], 3) == VA_STATUS_SUCCESS);

    VABufferID stale = ids[0];
    CHECK(vt->vaDestroyBuffer(ctx, stale) == VA_STATUS_SUCCESS);
    CHECK(vt->vaCreateBuffer(ctx, context, VAPictureParameterBufferType,
                             sizeof(VAPictureParameterBufferMPEG2), 1,
                              NULL, ids) == VA_STATUS_SUCCESS);
    CHECK(ids[0] != stale);
    CHECK(vt->vaMapBuffer(ctx, stale, &ptr) == VA_STATUS_ERROR_INVALID_BUFFER);
    CHECK(vt->vaDestroyBuffer(ctx, stale) == VA_STATUS_ERROR_INVALID_BUFFER);
    CHECK(vt->vaMapBuffer2(ctx, ids[0], &ptr, VA_MAPBUFFER_FLAG_WRITE) ==
          VA_STATUS_SUCCESS);
    memset(ptr, 42, sizeof(VAPictureParameterBufferMPEG2));
    CHECK(vt->vaUnmapBuffer(ctx, ids[0]) == VA_STATUS_SUCCESS);
    CHECK(vt->vaDestroyContext(ctx, context) == VA_STATUS_SUCCESS);
    CHECK(vt->vaCreateBuffer(ctx, context, VASliceDataBufferType, 1, 8,
                             NULL, &stale) == VA_STATUS_ERROR_INVALID_CONTEXT);
    CHECK(vt->vaDestroyBuffer(ctx, ids[0]) == VA_STATUS_SUCCESS);
    /* Leave the other buffers live for termination. */
}

int main(void)
{
    rm_device dev = {0};
    nv_layout_policy layout = {
        .supported_fourccs = { DRM_FORMAT_NV12 },
        .fourcc_count = 1,
    };
    nv_driver drv = { .rm = &dev, .layout = layout };
    struct VADriverVTable table;
    struct VADriverContext ctx = { .vtable = &table };
    nv_va_init_vtable(&ctx, &drv);
    CHECK(pthread_mutex_init(&drv.lock, NULL) == 0);
    CHECK(nv_va_surface_pool_init(&drv.surfaces) == 0);
    dev.profile.decoder = NVCFB0_VIDEO_DECODER;
    nv_drm_device_info info = {0};
    nv_presentation_init(&drv.presentation, &dev, &drv.layout, NV_PRESENTATION_SAME_GPU, &info, false);
    nv_decode_caps caps = {0};
    caps.codecs[NV_DECODE_CODEC_MPEG2] = (nv_decode_codec_caps){
        .supported = true, .max_width = 4096, .max_height = 4096,
        .max_surface_width = 4096, .max_surface_height = 4096,
        .max_bit_depth = 8, .chroma = NV_DECODE_CHROMA_420,
    };
    caps.codecs[NV_DECODE_CODEC_HEVC] = caps.codecs[NV_DECODE_CODEC_MPEG2];
    CHECK(nv_va_profiles_resolve(&drv.profiles, &dev.profile, &drv.layout, &caps, false) == 0);

    struct VADriverContext empty = {0};
    CHECK(table.vaBeginPicture(&empty, VA_INVALID_ID, VA_INVALID_SURFACE) ==
          VA_STATUS_ERROR_INVALID_CONTEXT);
    CHECK(table.vaSyncSurface(&empty, VA_INVALID_SURFACE) ==
          VA_STATUS_ERROR_INVALID_CONTEXT);
    CHECK(table.vaDestroyContext(NULL, VA_INVALID_ID) ==
          VA_STATUS_ERROR_INVALID_CONTEXT);
    CHECK(table.vaMapBuffer(&ctx, VA_INVALID_ID, NULL) ==
          VA_STATUS_ERROR_INVALID_PARAMETER);
    VAContextID context, stale;
    CHECK(table.vaCreateContext(&ctx, VA_INVALID_ID, -1, 360, 0, NULL, 0,
                                &context) == VA_STATUS_ERROR_INVALID_PARAMETER);
    VAConfigID config;
    VAEntrypoint unsupported;
    int entries = -1;
    CHECK(table.vaQueryConfigEntrypoints(&ctx, VAProfileHEVCMain, &unsupported,
                                         &entries) == VA_STATUS_ERROR_UNSUPPORTED_PROFILE);
    CHECK(entries == 0);
    CHECK(table.vaGetConfigAttributes(&ctx, VAProfileHEVCMain, VAEntrypointVLD,
                                      NULL, 0) == VA_STATUS_ERROR_UNSUPPORTED_PROFILE);
    CHECK(table.vaCreateConfig(&ctx, VAProfileHEVCMain, VAEntrypointVLD,
                               NULL, 0, &config) == VA_STATUS_ERROR_UNSUPPORTED_PROFILE);
    VAConfigAttrib attr = { VAConfigAttribRTFormat, VA_RT_FORMAT_YUV444 };
    CHECK(table.vaCreateConfig(&ctx, VAProfileMPEG2Main, VAEntrypointVLD,
                               &attr, 1, &config) ==
          VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT);
    attr.value = VA_RT_FORMAT_YUV420;
    CHECK(table.vaCreateConfig(&ctx, VAProfileMPEG2Main, VAEntrypointVLD,
                               &attr, 1, &config) == VA_STATUS_SUCCESS);
    VAProfile profile;
    VAEntrypoint entry;
    int count;
    CHECK(table.vaQueryConfigAttributes(&ctx, config, &profile, &entry,
                                        &attr, &count) == VA_STATUS_SUCCESS);
    CHECK(profile == VAProfileMPEG2Main && entry == VAEntrypointVLD);
    CHECK(count == 1 && attr.value == VA_RT_FORMAT_YUV420);

    CHECK(table.vaCreateContext(&ctx, config, 5000, 360, 0, NULL, 0,
                                &context) ==
          VA_STATUS_ERROR_RESOLUTION_NOT_SUPPORTED);
    CHECK(table.vaCreateContext(&ctx, config, 640, 360, 0, NULL, 0,
                                &stale) == VA_STATUS_SUCCESS);
    CHECK(table.vaDestroyContext(&ctx, stale) == VA_STATUS_SUCCESS);
    /* Context creation ignores the optional target hints. */
    VASurfaceID target = VA_INVALID_SURFACE;
    CHECK(table.vaCreateContext(&ctx, config, 640, 360, VA_PROGRESSIVE, &target,
                                1, &context) == VA_STATUS_SUCCESS);
    CHECK(table.vaDestroyContext(&ctx, stale) ==
          VA_STATUS_ERROR_INVALID_CONTEXT);
    CHECK(table.vaDestroyConfig(&ctx, config) == VA_STATUS_SUCCESS);
    CHECK(table.vaCreateContext(&ctx, config, 640, 360, 0, NULL, 0,
                                &stale) == VA_STATUS_ERROR_INVALID_CONFIG);
    check_buffers(&ctx, context);

    /* Writable export requests are rejected before any export resource is made. */
    VASurfaceID export_surface;
    CHECK(table.vaCreateSurfaces(&ctx, 640, 360, VA_RT_FORMAT_YUV420, 1,
                                 &export_surface) == VA_STATUS_SUCCESS);
    VADRMPRIME3SurfaceDescriptor export_desc;
    CHECK(table.vaExportSurfaceHandle(&ctx, export_surface,
                                      VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_3,
                                      VA_EXPORT_SURFACE_WRITE_ONLY |
                                      VA_EXPORT_SURFACE_COMPOSED_LAYERS,
                                      &export_desc) ==
          VA_STATUS_ERROR_UNIMPLEMENTED);
    CHECK(table.vaExportSurfaceHandle(&ctx, export_surface,
                                      VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_3,
                                      VA_EXPORT_SURFACE_READ_WRITE |
                                      VA_EXPORT_SURFACE_COMPOSED_LAYERS,
                                      &export_desc) ==
          VA_STATUS_ERROR_UNIMPLEMENTED);
    CHECK(table.vaDestroySurfaces(&ctx, &export_surface, 1) == VA_STATUS_SUCCESS);

    /* Config and surface queries must both report the device capabilities. */
    CHECK(rm_decode_caps_resolve(5, NULL, 0, &caps) == 0);
    dev.profile.decoder = GK104_MSVLD;
    dev.profile.reconstruction_class = GK104_MSPDEC;
    dev.profile.presentation_class = GF100_MSPPP;
    CHECK(nv_va_profiles_resolve(&drv.profiles, &dev.profile, &drv.layout, &caps, false) == 0);
    CHECK(table.vaCreateConfig(&ctx, VAProfileMPEG2Main, VAEntrypointVLD,
                               NULL, 0, &config) == VA_STATUS_SUCCESS);
    attr.type = VAConfigAttribMaxPictureWidth;
    CHECK(table.vaGetConfigAttributes(&ctx, VAProfileMPEG2Main, VAEntrypointVLD,
                                      &attr, 1) == VA_STATUS_SUCCESS);
    CHECK(attr.value == 4032);
    attr.type = VAConfigAttribMaxPictureHeight;
    CHECK(table.vaGetConfigAttributes(&ctx, VAProfileMPEG2Main, VAEntrypointVLD,
                                      &attr, 1) == VA_STATUS_SUCCESS);
    CHECK(attr.value == 4048);
    VASurfaceAttrib attrs[3];
    unsigned num_attrs = 3;
    CHECK(table.vaQuerySurfaceAttributes(&ctx, config, attrs, &num_attrs) == VA_STATUS_SUCCESS);
    CHECK(attrs[1].type == VASurfaceAttribMaxWidth && attrs[1].value.value.i == 4032);
    CHECK(attrs[2].type == VASurfaceAttribMaxHeight && attrs[2].value.value.i == 4048);
    CHECK(table.vaCreateContext(&ctx, config, 4032, 4048, VA_PROGRESSIVE,
                                NULL, 0, &context) == VA_STATUS_SUCCESS);
    nv_va_context *decoder = nv_va_pool_get(&drv.contexts, context);
    nv_picture oversized = { .coded = { 4033, 384 } };
    CHECK(nv_va_submit_picture(decoder, &oversized) == VA_STATUS_ERROR_RESOLUTION_NOT_SUPPORTED);
    nv_surface field_target = {
        .lock = PTHREAD_MUTEX_INITIALIZER, .writer_id = context,
        .width = 720, .height = 480, .coded_width = 720, .coded_height = 480,
    };
    nv_picture second = { .target = &field_target, .coded = { 720, 480 }, .part = NV_SECOND_FIELD };
    CHECK(nv_va_submit_picture(decoder, &second) == VA_STATUS_ERROR_INVALID_SURFACE);
    field_target.first_field = true;
    field_target.writer_sequence = decoder->decoder.sequence + 1;
    CHECK(nv_va_submit_picture(decoder, &second) == VA_STATUS_ERROR_INVALID_SURFACE);
    pthread_mutex_destroy(&field_target.lock);
    CHECK(!decoder->decoder.opened);

    /* Render parsing runs without drv->lock and pins buffer storage. */
    const nv_va_codec_ops *saved_codec = decoder->codec;
    void *saved_state = decoder->state;
    decoder->codec = &probe_codec;
    decoder->state = NULL;
    VASurfaceID probe_surface;
    CHECK(table.vaCreateSurfaces(&ctx, 64, 64, VA_RT_FORMAT_YUV420, 1,
                                 &probe_surface) == VA_STATUS_SUCCESS);
    CHECK(table.vaBeginPicture(&ctx, context, probe_surface) == VA_STATUS_SUCCESS);
    uint8_t probe_bytes[8] = { 0x6b, 1, 2, 3, 4, 5, 6, 7 };
    VABufferID probe_buffer;
    CHECK(table.vaCreateBuffer(&ctx, context, VASliceDataBufferType, 1,
                               sizeof probe_bytes, probe_bytes,
                               &probe_buffer) == VA_STATUS_SUCCESS);
    probe_expected = probe_bytes[0];
    probe_calls = 0;
    CHECK(table.vaRenderPicture(&ctx, context, &probe_buffer, 1) ==
          VA_STATUS_SUCCESS);
    CHECK(probe_calls == 1);
    CHECK(table.vaDestroyBuffer(&ctx, probe_buffer) == VA_STATUS_SUCCESS);
    CHECK(table.vaEndPicture(&ctx, context) ==
          VA_STATUS_ERROR_INVALID_PARAMETER);
    CHECK(table.vaDestroySurfaces(&ctx, &probe_surface, 1) == VA_STATUS_SUCCESS);
    decoder->codec = saved_codec;
    decoder->state = saved_state;

    CHECK(table.vaDestroyContext(&ctx, context) == VA_STATUS_SUCCESS);
    CHECK(table.vaDestroyConfig(&ctx, config) == VA_STATUS_SUCCESS);

    /* Quarantine keeps picture surfaces and provisional storages alive. */
    nv_surface *held = NULL;
    nv_surface_desc held_desc = {
        .width = 64, .height = 64, .fourcc = DRM_FORMAT_NV12,
    };
    CHECK(surface_create(&dev, &drv.layout, &held_desc, &held) == 0);
    nv_surface_storage *held_storage = calloc(1, sizeof *held_storage);
    CHECK(held_storage);
    held_storage->objects[0].prime_fd = -1;
    atomic_init(&held_storage->refs, 1);
    nv_picture held_pic = { .target = held };
    nv_surface_update held_update = { .decode = held_storage };
    nv_decoder_guard guard = {0};
    uint32_t held_refs = held->refs;
    nv_quarantine_add(&drv, &held_pic, &held_update, NULL, &guard);
    CHECK(held->refs == held_refs + 1 && held_storage->refs == 2);
    CHECK(drv.quarantine != NULL);
    nv_quarantine_release_all(&drv);
    CHECK(held->refs == held_refs && drv.quarantine == NULL);
    surface_unref(held);

    nv_va_pool_fini(&drv.contexts, nv_va_context_free);
    nv_va_pool_fini(&drv.buffers, nv_va_buffer_free);
    nv_va_pool_fini(&drv.configs, free);
    nv_va_surface_pool_fini(&drv.surfaces);
    pthread_mutex_destroy(&drv.lock);
    return 0;
}
