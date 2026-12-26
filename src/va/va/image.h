#ifndef NV_VA_IMAGE_H
#define NV_VA_IMAGE_H

#include <stdatomic.h>
#include <stdint.h>

#include <va/va.h>

#include "rm/profile.h"
#include "video/fence.h"
#include "video/surface.h"

typedef struct nv_driver nv_driver;

typedef struct nv_va_image {
   nv_driver* drv;
   VAImage desc;
   uint32_t drm_fourcc;
   nv_surface_storage* storage;
   nv_fence last_write;
   atomic_uint refs;
} nv_va_image;

unsigned nv_va_image_format_count(void);
VAStatus nv_va_image_query_formats(const rm_profile* profile, VAImageFormat* format_list, int* num_formats);
VAStatus nv_va_image_create(nv_driver* drv, const VAImageFormat* format, int width, int height, VAImage* image);
VAStatus nv_va_image_destroy(nv_driver* drv, VAImageID image_id);
VAStatus nv_va_image_get(nv_driver* drv, VASurfaceID surface_id, int x, int y, unsigned width, unsigned height, VAImageID image_id);
void nv_va_image_free(void* object);

#endif
