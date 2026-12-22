#include "driver.h"

#include <errno.h>

#include <va/va_backend.h>

#include "buffer.h"
#include "context.h"
#include "export.h"
#include "log.h"

static inline nv_driver *driver_from_context(VADriverContextP ctx)
{
    return ctx ? ctx->pDriverData : NULL;
}

#define NV_VA_GET_DRIVER(ctx, drv)                        \
    nv_driver *drv = driver_from_context(ctx);            \
    if (!drv) {                                           \
        return VA_STATUS_ERROR_INVALID_CONTEXT;           \
    }

#define NV_VA_STUB()                                      \
    do {                                                  \
        NV_LOG(NV_LOG_WARN, "not implemented");           \
        return VA_STATUS_ERROR_UNIMPLEMENTED;             \
    } while (0)

static VAStatus nv_va_terminate(VADriverContextP ctx)
{
    nv_driver *drv = driver_from_context(ctx);
    if (!drv) {
        return VA_STATUS_SUCCESS;
    }
    ctx->pDriverData = NULL;
    nv_driver_close(drv);
    return VA_STATUS_SUCCESS;
}

static VAStatus nv_va_query_config_profiles(VADriverContextP ctx,
                                            VAProfile *profile_list,
                                            int *num_profiles)
{
    NV_VA_GET_DRIVER(ctx, drv);
    if (!profile_list || !num_profiles) {
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }
    for (uint32_t i = 0; i < drv->profiles.count; ++i) {
        profile_list[i] = drv->profiles.list[i];
    }
    *num_profiles = (int)drv->profiles.count;
    NV_LOG(NV_LOG_DEBUG, "returning %u profile(s)", drv->profiles.count);
    return VA_STATUS_SUCCESS;
}

static VAStatus nv_va_query_config_entrypoints(VADriverContextP ctx,
                                               VAProfile profile,
                                               VAEntrypoint *entrypoint_list,
                                               int *num_entrypoints)
{
    NV_VA_GET_DRIVER(ctx, drv);
    if (!entrypoint_list || !num_entrypoints) {
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }
    *num_entrypoints = 0;
    if (!nv_va_profiles_contains(&drv->profiles, profile)) {
        return VA_STATUS_ERROR_UNSUPPORTED_PROFILE;
    }
    entrypoint_list[0] = VAEntrypointVLD;
    *num_entrypoints = 1;
    return VA_STATUS_SUCCESS;
}

static VAStatus nv_va_get_config_attributes(VADriverContextP ctx,
                                            VAProfile profile,
                                            VAEntrypoint entrypoint,
                                            VAConfigAttrib *attrib_list,
                                            int num_attribs)
{
    NV_VA_GET_DRIVER(ctx, drv);
    if (num_attribs < 0 || (num_attribs > 0 && !attrib_list)) {
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }
    if (entrypoint != VAEntrypointVLD) {
        return VA_STATUS_ERROR_UNSUPPORTED_ENTRYPOINT;
    }
    if (!nv_va_profiles_contains(&drv->profiles, profile)) {
        return VA_STATUS_ERROR_UNSUPPORTED_PROFILE;
    }

    const nv_va_profile_desc *desc = nv_va_profile_find(profile, entrypoint);
    if (!desc) {
        return VA_STATUS_ERROR_UNSUPPORTED_PROFILE;
    }

    for (int i = 0; i < num_attribs; ++i) {
        uint32_t value = 0;
        int rc = nv_va_config_attrib_value(desc, &drv->rm->profile.layout,
                                           &drv->profiles.hardware,
                                           attrib_list[i].type, &value);
        if (rc) {
            NV_LOG(NV_LOG_WARN, "failed to resolve config attribute %d",
                   attrib_list[i].type);
            return VA_STATUS_ERROR_INVALID_PARAMETER;
        }
        attrib_list[i].value = value;
    }
    return VA_STATUS_SUCCESS;
}

static VAStatus nv_va_create_config(VADriverContextP ctx, VAProfile profile,
                                    VAEntrypoint entrypoint,
                                    VAConfigAttrib *attrib_list,
                                    int num_attribs, VAConfigID *config_id)
{
    NV_VA_GET_DRIVER(ctx, drv);
    if (!config_id || num_attribs < 0 || (num_attribs && !attrib_list)) {
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }
    return nv_va_config_pool_create(drv, profile, entrypoint, attrib_list,
                                    num_attribs, config_id);
}

static VAStatus nv_va_destroy_config(VADriverContextP ctx, VAConfigID config_id)
{
    NV_VA_GET_DRIVER(ctx, drv);
    return nv_va_config_pool_destroy(drv, config_id);
}

static VAStatus nv_va_query_config_attributes(VADriverContextP ctx,
                                              VAConfigID config_id,
                                              VAProfile *profile,
                                              VAEntrypoint *entrypoint,
                                              VAConfigAttrib *attrib_list,
                                              int *num_attribs)
{
    NV_VA_GET_DRIVER(ctx, drv);
    if (!profile || !entrypoint || !attrib_list || !num_attribs) {
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }
    nv_va_config config;
    VAStatus status = nv_va_config_pool_get(drv, config_id, &config);
    if (status != VA_STATUS_SUCCESS) {
        return status;
    }
    *profile = config.desc.profile;
    *entrypoint = config.desc.entrypoint;
    attrib_list[0] = (VAConfigAttrib){
        .type = VAConfigAttribRTFormat,
        .value = config.desc.rt_formats,
    };
    *num_attribs = 1;
    return VA_STATUS_SUCCESS;
}

static VAStatus nv_va_create_surfaces(VADriverContextP ctx, int width,
                                      int height, int format, int num_surfaces,
                                      VASurfaceID *surfaces)
{
    NV_VA_GET_DRIVER(ctx, drv);
    if (width <= 0 || height <= 0 || num_surfaces <= 0 || !surfaces) {
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }
    return nv_va_surface_pool_create(&drv->surfaces, drv->rm,
                                     &drv->presentation,
                                     (uint32_t)format, (uint32_t)width,
                                     (uint32_t)height, NULL, 0,
                                     (uint32_t)num_surfaces, surfaces);
}

static VAStatus nv_va_destroy_surfaces(VADriverContextP ctx,
                                       VASurfaceID *surface_list,
                                       int num_surfaces)
{
    NV_VA_GET_DRIVER(ctx, drv);
    if (num_surfaces < 0 ||
        (num_surfaces > 0 && !surface_list)) {
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }
    return nv_va_surface_pool_destroy(&drv->surfaces, surface_list,
                                      (uint32_t)num_surfaces);
}

static VAStatus nv_va_create_context(VADriverContextP ctx, VAConfigID config_id,
                                     int picture_width, int picture_height,
                                     int flag, VASurfaceID *render_targets,
                                     int num_render_targets,
                                     VAContextID *context)
{
    /* The client chooses the actual target at vaBeginPicture. */
    (void)render_targets;
    (void)num_render_targets;

    NV_VA_GET_DRIVER(ctx, drv);
    if (!context || picture_width <= 0 || picture_height <= 0 ||
        (flag & ~VA_PROGRESSIVE)) {
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }
    return nv_va_context_pool_create(drv, config_id, picture_width,
                                     picture_height, flag, context);
}

static VAStatus nv_va_destroy_context(VADriverContextP ctx,
                                      VAContextID context)
{
    NV_VA_GET_DRIVER(ctx, drv);
    return nv_va_context_pool_destroy(drv, context);
}

static VAStatus nv_va_create_buffer(VADriverContextP ctx, VAContextID context,
                                    VABufferType type, unsigned int size,
                                    unsigned int num_elements, void *data,
                                    VABufferID *buf_id)
{
    NV_VA_GET_DRIVER(ctx, drv);
    if (!buf_id || !size || !num_elements || num_elements > SIZE_MAX / size) {
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }
    return nv_va_buffer_pool_create(drv, context, type, size, num_elements,
                                    data, buf_id);
}

static VAStatus nv_va_buffer_set_num_elements(VADriverContextP ctx,
                                              VABufferID buf_id,
                                              unsigned int num_elements)
{
    NV_VA_GET_DRIVER(ctx, drv);
    return nv_va_buffer_pool_set_count(drv, buf_id, num_elements);
}

static VAStatus nv_va_map_buffer2(VADriverContextP ctx, VABufferID buf_id,
                                  void **pbuf, uint32_t flags)
{
    NV_VA_GET_DRIVER(ctx, drv);
    if (!pbuf || (flags & ~(VA_MAPBUFFER_FLAG_READ | VA_MAPBUFFER_FLAG_WRITE))) {
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }
    return nv_va_buffer_pool_map(drv, buf_id, pbuf);
}

static VAStatus nv_va_map_buffer(VADriverContextP ctx, VABufferID buf_id,
                                 void **pbuf)
{
    return nv_va_map_buffer2(ctx, buf_id, pbuf, VA_MAPBUFFER_FLAG_DEFAULT);
}

static VAStatus nv_va_unmap_buffer(VADriverContextP ctx, VABufferID buf_id)
{
    NV_VA_GET_DRIVER(ctx, drv);
    return nv_va_buffer_pool_unmap(drv, buf_id);
}

static VAStatus nv_va_buffer_info(VADriverContextP ctx, VABufferID buf_id,
                                  VABufferType *type, unsigned int *size,
                                  unsigned int *num_elements)
{
    NV_VA_GET_DRIVER(ctx, drv);
    if (!type || !size || !num_elements) {
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }
    return nv_va_buffer_pool_info(drv, buf_id, type, size, num_elements);
}

static VAStatus nv_va_destroy_buffer(VADriverContextP ctx,
                                     VABufferID buffer_id)
{
    NV_VA_GET_DRIVER(ctx, drv);
    return nv_va_buffer_pool_destroy(drv, buffer_id);
}

static VAStatus nv_va_begin_picture(VADriverContextP ctx, VAContextID context,
                                    VASurfaceID render_target)
{
    NV_VA_GET_DRIVER(ctx, drv);
    return nv_va_context_begin(drv, context, render_target);
}

static VAStatus nv_va_render_picture(VADriverContextP ctx, VAContextID context,
                                     VABufferID *buffers, int num_buffers)
{
    NV_VA_GET_DRIVER(ctx, drv);
    if (num_buffers <= 0 || !buffers) {
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }
    return nv_va_context_render(drv, context, buffers, num_buffers);
}

static VAStatus nv_va_end_picture(VADriverContextP ctx, VAContextID context)
{
    NV_VA_GET_DRIVER(ctx, drv);
    return nv_va_context_end(drv, context);
}

static VAStatus nv_va_sync_surface(VADriverContextP ctx,
                                   VASurfaceID render_target)
{
    NV_VA_GET_DRIVER(ctx, drv);
    return nv_va_surface_wait(&drv->surfaces, render_target, VA_TIMEOUT_INFINITE, NULL);
}

static VAStatus nv_va_query_surface_status(VADriverContextP ctx,
                                           VASurfaceID render_target,
                                           VASurfaceStatus *status)
{
    NV_VA_GET_DRIVER(ctx, drv);
    if (!status) {
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }
    return nv_va_surface_wait(&drv->surfaces, render_target, 0, status);
}

static VAStatus nv_va_query_surface_error(VADriverContextP ctx,
                                          VASurfaceID render_target,
                                          VAStatus error_status,
                                          void **error_info)
{
    NV_VA_GET_DRIVER(ctx, drv);
    (void)render_target;
    (void)error_status;
    (void)error_info;
    NV_VA_STUB();
}

static VAStatus nv_va_put_surface(VADriverContextP ctx, VASurfaceID surface,
                                  void *draw, short srcx, short srcy,
                                  unsigned short srcw, unsigned short srch,
                                  short destx, short desty,
                                  unsigned short destw, unsigned short desth,
                                  VARectangle *cliprects,
                                  unsigned int number_cliprects,
                                  unsigned int flags)
{
    NV_VA_GET_DRIVER(ctx, drv);
    (void)surface;
    (void)draw;
    (void)srcx;
    (void)srcy;
    (void)srcw;
    (void)srch;
    (void)destx;
    (void)desty;
    (void)destw;
    (void)desth;
    (void)cliprects;
    (void)number_cliprects;
    (void)flags;
    NV_VA_STUB();
}

static VAStatus nv_va_query_image_formats(VADriverContextP ctx,
                                          VAImageFormat *format_list,
                                          int *num_formats)
{
    NV_VA_GET_DRIVER(ctx, drv);
    if (!format_list || !num_formats) {
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }
    /* FFmpeg also uses this list to select its hardware frame format. */
    format_list[0] = (VAImageFormat){
        .fourcc = VA_FOURCC_NV12,
        .byte_order = VA_LSB_FIRST,
        .bits_per_pixel = 12,
    };
    *num_formats = 1;
    return VA_STATUS_SUCCESS;
}

static VAStatus nv_va_create_image(VADriverContextP ctx, VAImageFormat *format,
                                   int width, int height, VAImage *image)
{
    NV_VA_GET_DRIVER(ctx, drv);
    (void)format;
    (void)width;
    (void)height;
    (void)image;
    NV_VA_STUB();
}

static VAStatus nv_va_derive_image(VADriverContextP ctx, VASurfaceID surface,
                                   VAImage *image)
{
    NV_VA_GET_DRIVER(ctx, drv);
    (void)surface;
    (void)image;
    NV_VA_STUB();
}

static VAStatus nv_va_destroy_image(VADriverContextP ctx, VAImageID image)
{
    NV_VA_GET_DRIVER(ctx, drv);
    (void)image;
    NV_VA_STUB();
}

static VAStatus nv_va_set_image_palette(VADriverContextP ctx, VAImageID image,
                                        unsigned char *palette)
{
    NV_VA_GET_DRIVER(ctx, drv);
    (void)image;
    (void)palette;
    NV_VA_STUB();
}

static VAStatus nv_va_get_image(VADriverContextP ctx, VASurfaceID surface,
                                int x, int y, unsigned int width,
                                unsigned int height, VAImageID image)
{
    NV_VA_GET_DRIVER(ctx, drv);
    (void)surface;
    (void)x;
    (void)y;
    (void)width;
    (void)height;
    (void)image;
    NV_VA_STUB();
}

static VAStatus nv_va_put_image(VADriverContextP ctx, VASurfaceID surface,
                                VAImageID image, int src_x, int src_y,
                                unsigned int src_width,
                                unsigned int src_height, int dest_x,
                                int dest_y, unsigned int dest_width,
                                unsigned int dest_height)
{
    NV_VA_GET_DRIVER(ctx, drv);
    (void)surface;
    (void)image;
    (void)src_x;
    (void)src_y;
    (void)src_width;
    (void)src_height;
    (void)dest_x;
    (void)dest_y;
    (void)dest_width;
    (void)dest_height;
    NV_VA_STUB();
}

static VAStatus nv_va_query_subpicture_formats(VADriverContextP ctx,
                                               VAImageFormat *format_list,
                                               unsigned int *flags,
                                               unsigned int *num_formats)
{
    NV_VA_GET_DRIVER(ctx, drv);
    (void)format_list;
    (void)flags;
    (void)num_formats;
    NV_VA_STUB();
}

static VAStatus nv_va_create_subpicture(VADriverContextP ctx, VAImageID image,
                                        VASubpictureID *subpicture)
{
    NV_VA_GET_DRIVER(ctx, drv);
    (void)image;
    (void)subpicture;
    NV_VA_STUB();
}

static VAStatus nv_va_destroy_subpicture(VADriverContextP ctx,
                                         VASubpictureID subpicture)
{
    NV_VA_GET_DRIVER(ctx, drv);
    (void)subpicture;
    NV_VA_STUB();
}

static VAStatus nv_va_set_subpicture_image(VADriverContextP ctx,
                                           VASubpictureID subpicture,
                                           VAImageID image)
{
    NV_VA_GET_DRIVER(ctx, drv);
    (void)subpicture;
    (void)image;
    NV_VA_STUB();
}

static VAStatus nv_va_set_subpicture_chromakey(VADriverContextP ctx,
                                               VASubpictureID subpicture,
                                               unsigned int chromakey_min,
                                               unsigned int chromakey_max,
                                               unsigned int chromakey_mask)
{
    NV_VA_GET_DRIVER(ctx, drv);
    (void)subpicture;
    (void)chromakey_min;
    (void)chromakey_max;
    (void)chromakey_mask;
    NV_VA_STUB();
}

static VAStatus nv_va_set_subpicture_global_alpha(VADriverContextP ctx,
                                                  VASubpictureID subpicture,
                                                  float global_alpha)
{
    NV_VA_GET_DRIVER(ctx, drv);
    (void)subpicture;
    (void)global_alpha;
    NV_VA_STUB();
}

static VAStatus nv_va_associate_subpicture(VADriverContextP ctx,
                                           VASubpictureID subpicture,
                                           VASurfaceID *target_surfaces,
                                           int num_surfaces, short src_x,
                                           short src_y, unsigned short src_width,
                                           unsigned short src_height,
                                           short dest_x, short dest_y,
                                           unsigned short dest_width,
                                           unsigned short dest_height,
                                           unsigned int flags)
{
    NV_VA_GET_DRIVER(ctx, drv);
    (void)subpicture;
    (void)target_surfaces;
    (void)num_surfaces;
    (void)src_x;
    (void)src_y;
    (void)src_width;
    (void)src_height;
    (void)dest_x;
    (void)dest_y;
    (void)dest_width;
    (void)dest_height;
    (void)flags;
    NV_VA_STUB();
}

static VAStatus nv_va_deassociate_subpicture(VADriverContextP ctx,
                                             VASubpictureID subpicture,
                                             VASurfaceID *target_surfaces,
                                             int num_surfaces)
{
    NV_VA_GET_DRIVER(ctx, drv);
    (void)subpicture;
    (void)target_surfaces;
    (void)num_surfaces;
    NV_VA_STUB();
}

static VAStatus nv_va_query_display_attributes(VADriverContextP ctx,
                                               VADisplayAttribute *attr_list,
                                               int *num_attributes)
{
    NV_VA_GET_DRIVER(ctx, drv);
    (void)attr_list;
    (void)num_attributes;
    NV_VA_STUB();
}

static VAStatus nv_va_get_display_attributes(VADriverContextP ctx,
                                             VADisplayAttribute *attr_list,
                                             int num_attributes)
{
    NV_VA_GET_DRIVER(ctx, drv);
    (void)attr_list;
    (void)num_attributes;
    NV_VA_STUB();
}

static VAStatus nv_va_set_display_attributes(VADriverContextP ctx,
                                             VADisplayAttribute *attr_list,
                                             int num_attributes)
{
    NV_VA_GET_DRIVER(ctx, drv);
    (void)attr_list;
    (void)num_attributes;
    NV_VA_STUB();
}

static VAStatus nv_va_lock_surface(VADriverContextP ctx, VASurfaceID surface,
                                   unsigned int *fourcc,
                                   unsigned int *luma_stride,
                                   unsigned int *chroma_u_stride,
                                   unsigned int *chroma_v_stride,
                                   unsigned int *luma_offset,
                                   unsigned int *chroma_u_offset,
                                   unsigned int *chroma_v_offset,
                                   unsigned int *buffer_name, void **buffer)
{
    NV_VA_GET_DRIVER(ctx, drv);
    (void)surface;
    (void)fourcc;
    (void)luma_stride;
    (void)chroma_u_stride;
    (void)chroma_v_stride;
    (void)luma_offset;
    (void)chroma_u_offset;
    (void)chroma_v_offset;
    (void)buffer_name;
    (void)buffer;
    NV_VA_STUB();
}

static VAStatus nv_va_unlock_surface(VADriverContextP ctx,
                                     VASurfaceID surface)
{
    NV_VA_GET_DRIVER(ctx, drv);
    (void)surface;
    NV_VA_STUB();
}

static VAStatus nv_va_get_surface_attributes(VADriverContextP dpy,
                                             VAConfigID config,
                                             VASurfaceAttrib *attrib_list,
                                             unsigned int num_attribs)
{
    NV_VA_GET_DRIVER(dpy, drv);
    (void)config;
    (void)attrib_list;
    (void)num_attribs;
    NV_VA_STUB();
}

static VAStatus nv_va_create_surfaces2(VADriverContextP ctx,
                                      unsigned int format,
                                      unsigned int width,
                                      unsigned int height,
                                      VASurfaceID *surfaces,
                                      unsigned int num_surfaces,
                                      VASurfaceAttrib *attrib_list,
                                      unsigned int num_attribs)
{
    NV_VA_GET_DRIVER(ctx, drv);
    if (!surfaces || !width || !height || !num_surfaces ||
        (num_attribs > 0 && !attrib_list)) {
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }
    return nv_va_surface_pool_create(&drv->surfaces, drv->rm,
                                     &drv->presentation, format, width,
                                     height, attrib_list, num_attribs,
                                     num_surfaces, surfaces);
}

static VAStatus nv_va_query_surface_attributes(VADriverContextP dpy,
                                               VAConfigID config,
                                               VASurfaceAttrib *attrib_list,
                                               unsigned int *num_attribs)
{
    NV_VA_GET_DRIVER(dpy, drv);
    if (!num_attribs) {
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }
    nv_va_config cfg;
    VAStatus status = nv_va_config_pool_get(drv, config, &cfg);
    if (status != VA_STATUS_SUCCESS) {
        return status;
    }
    const nv_va_codec_ops *ops = drv->profiles.frontend[cfg.desc.codec];
    return ops->surface_attributes(&drv->profiles.hardware.codecs[cfg.desc.codec],
                                   attrib_list, num_attribs);
}

static VAStatus nv_va_acquire_buffer_handle(VADriverContextP ctx,
                                            VABufferID buf_id,
                                            VABufferInfo *buf_info)
{
    NV_VA_GET_DRIVER(ctx, drv);
    (void)buf_id;
    (void)buf_info;
    NV_VA_STUB();
}

static VAStatus nv_va_release_buffer_handle(VADriverContextP ctx,
                                            VABufferID buf_id)
{
    NV_VA_GET_DRIVER(ctx, drv);
    (void)buf_id;
    NV_VA_STUB();
}

static VAStatus nv_va_create_mf_context(VADriverContextP ctx,
                                        VAMFContextID *mfe_context)
{
    NV_VA_GET_DRIVER(ctx, drv);
    (void)mfe_context;
    NV_VA_STUB();
}

static VAStatus nv_va_mf_add_context(VADriverContextP ctx,
                                     VAMFContextID mf_context,
                                     VAContextID context)
{
    NV_VA_GET_DRIVER(ctx, drv);
    (void)mf_context;
    (void)context;
    NV_VA_STUB();
}

static VAStatus nv_va_mf_release_context(VADriverContextP ctx,
                                         VAMFContextID mf_context,
                                         VAContextID context)
{
    NV_VA_GET_DRIVER(ctx, drv);
    (void)mf_context;
    (void)context;
    NV_VA_STUB();
}

static VAStatus nv_va_mf_submit(VADriverContextP ctx, VAMFContextID mf_context,
                                VAContextID *contexts, int num_contexts)
{
    NV_VA_GET_DRIVER(ctx, drv);
    (void)mf_context;
    (void)contexts;
    (void)num_contexts;
    NV_VA_STUB();
}

static VAStatus nv_va_create_buffer2(VADriverContextP ctx, VAContextID context,
                                     VABufferType type, unsigned int width,
                                     unsigned int height,
                                     unsigned int *unit_size,
                                     unsigned int *pitch, VABufferID *buf_id)
{
    NV_VA_GET_DRIVER(ctx, drv);
    (void)context;
    (void)type;
    (void)width;
    (void)height;
    (void)unit_size;
    (void)pitch;
    (void)buf_id;
    NV_VA_STUB();
}

static VAStatus nv_va_query_processing_rate(
    VADriverContextP ctx, VAConfigID config_id,
    VAProcessingRateParameter *proc_buf, unsigned int *processing_rate)
{
    NV_VA_GET_DRIVER(ctx, drv);
    (void)config_id;
    (void)proc_buf;
    (void)processing_rate;
    NV_VA_STUB();
}

static VAStatus nv_va_export_surface_handle(VADriverContextP ctx,
                                            VASurfaceID surface_id,
                                            uint32_t mem_type, uint32_t flags,
                                            void *descriptor)
{
    NV_VA_GET_DRIVER(ctx, drv);
    VAStatus status = nv_va_export_surface(drv, surface_id, mem_type, flags,
                                           descriptor);
    if (status != VA_STATUS_SUCCESS) {
        NV_LOG(NV_LOG_WARN, "vaExportSurfaceHandle(0x%x) failed: %d",
               surface_id, status);
    }
    return status;
}

static VAStatus nv_va_sync_surface2(VADriverContextP ctx, VASurfaceID surface,
                                    uint64_t timeout_ns)
{
    NV_VA_GET_DRIVER(ctx, drv);
    return nv_va_surface_wait(&drv->surfaces, surface, timeout_ns, NULL);
}

static VAStatus nv_va_sync_buffer(VADriverContextP ctx, VABufferID buf_id,
                                  uint64_t timeout_ns)
{
    NV_VA_GET_DRIVER(ctx, drv);
    (void)buf_id;
    (void)timeout_ns;
    NV_VA_STUB();
}

static VAStatus nv_va_copy(VADriverContextP ctx, VACopyObject *dst,
                           VACopyObject *src, VACopyOption option)
{
    NV_VA_GET_DRIVER(ctx, drv);
    (void)dst;
    (void)src;
    (void)option;
    NV_VA_STUB();
}

static const struct VADriverVTable nv_vtable = {
    .vaTerminate = nv_va_terminate,
    .vaQueryConfigProfiles = nv_va_query_config_profiles,
    .vaQueryConfigEntrypoints = nv_va_query_config_entrypoints,
    .vaGetConfigAttributes = nv_va_get_config_attributes,
    .vaCreateConfig = nv_va_create_config,
    .vaDestroyConfig = nv_va_destroy_config,
    .vaQueryConfigAttributes = nv_va_query_config_attributes,
    .vaCreateSurfaces = nv_va_create_surfaces,
    .vaDestroySurfaces = nv_va_destroy_surfaces,
    .vaCreateContext = nv_va_create_context,
    .vaDestroyContext = nv_va_destroy_context,
    .vaCreateBuffer = nv_va_create_buffer,
    .vaBufferSetNumElements = nv_va_buffer_set_num_elements,
    .vaMapBuffer = nv_va_map_buffer,
    .vaUnmapBuffer = nv_va_unmap_buffer,
    .vaDestroyBuffer = nv_va_destroy_buffer,
    .vaBeginPicture = nv_va_begin_picture,
    .vaRenderPicture = nv_va_render_picture,
    .vaEndPicture = nv_va_end_picture,
    .vaSyncSurface = nv_va_sync_surface,
    .vaQuerySurfaceStatus = nv_va_query_surface_status,
    .vaQuerySurfaceError = nv_va_query_surface_error,
    .vaPutSurface = nv_va_put_surface,
    .vaQueryImageFormats = nv_va_query_image_formats,
    .vaCreateImage = nv_va_create_image,
    .vaDeriveImage = nv_va_derive_image,
    .vaDestroyImage = nv_va_destroy_image,
    .vaSetImagePalette = nv_va_set_image_palette,
    .vaGetImage = nv_va_get_image,
    .vaPutImage = nv_va_put_image,
    .vaQuerySubpictureFormats = nv_va_query_subpicture_formats,
    .vaCreateSubpicture = nv_va_create_subpicture,
    .vaDestroySubpicture = nv_va_destroy_subpicture,
    .vaSetSubpictureImage = nv_va_set_subpicture_image,
    .vaSetSubpictureChromakey = nv_va_set_subpicture_chromakey,
    .vaSetSubpictureGlobalAlpha = nv_va_set_subpicture_global_alpha,
    .vaAssociateSubpicture = nv_va_associate_subpicture,
    .vaDeassociateSubpicture = nv_va_deassociate_subpicture,
    .vaQueryDisplayAttributes = nv_va_query_display_attributes,
    .vaGetDisplayAttributes = nv_va_get_display_attributes,
    .vaSetDisplayAttributes = nv_va_set_display_attributes,
    .vaBufferInfo = nv_va_buffer_info,
    .vaLockSurface = nv_va_lock_surface,
    .vaUnlockSurface = nv_va_unlock_surface,
    .vaGetSurfaceAttributes = nv_va_get_surface_attributes,
    .vaCreateSurfaces2 = nv_va_create_surfaces2,
    .vaQuerySurfaceAttributes = nv_va_query_surface_attributes,
    .vaAcquireBufferHandle = nv_va_acquire_buffer_handle,
    .vaReleaseBufferHandle = nv_va_release_buffer_handle,
    .vaCreateMFContext = nv_va_create_mf_context,
    .vaMFAddContext = nv_va_mf_add_context,
    .vaMFReleaseContext = nv_va_mf_release_context,
    .vaMFSubmit = nv_va_mf_submit,
    .vaCreateBuffer2 = nv_va_create_buffer2,
    .vaQueryProcessingRate = nv_va_query_processing_rate,
    .vaExportSurfaceHandle = nv_va_export_surface_handle,
    .vaSyncSurface2 = nv_va_sync_surface2,
    .vaSyncBuffer = nv_va_sync_buffer,
    .vaCopy = nv_va_copy,
    .vaMapBuffer2 = nv_va_map_buffer2,
};

void nv_va_init_vtable(VADriverContextP ctx, nv_driver *drv)
{
    ctx->pDriverData = drv;
    ctx->max_profiles = (int)NV_VA_MAX_PROFILES;
    ctx->max_entrypoints = 1;
    ctx->max_attributes = 1;
    ctx->max_display_attributes = 1;
    ctx->max_image_formats = 1;
    ctx->max_subpic_formats = 1;
    ctx->str_vendor = "VA-API NVDEC driver";
    *ctx->vtable = nv_vtable;
}

__attribute__((visibility("default")))
VAStatus __vaDriverInit_1_0(VADriverContextP ctx)
{
    nv_log_init();
    if (!ctx || !ctx->vtable) {
        NV_LOG(NV_LOG_ERROR, "invalid VA driver context");
        return VA_STATUS_ERROR_INVALID_CONTEXT;
    }

    nv_driver *drv = NULL;
    int rc = nv_driver_open(ctx, &drv);
    if (rc) {
        switch (rc) {
        case -ENOMEM:
            return VA_STATUS_ERROR_ALLOCATION_FAILED;
        case -ENODEV:
        case -EBADF:
        case -EINVAL:
        case -ENOENT:
        case -ERANGE:
            return VA_STATUS_ERROR_INVALID_DISPLAY;
        case -ENOTSUP:
            return VA_STATUS_ERROR_UNSUPPORTED_PROFILE;
        default:
            return VA_STATUS_ERROR_OPERATION_FAILED;
        }
    }

    nv_va_init_vtable(ctx, drv);
    return VA_STATUS_SUCCESS;
}
