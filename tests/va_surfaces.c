#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <drm_fourcc.h>
#include <va/va_drmcommon.h>

#include <classes/dma-copy/clc1b5.h>

#include "driver.h"
#include "surface.h"

static int failures;

#define CHECK(cond)                                                   \
    do {                                                              \
        if (!(cond)) {                                                \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__,  \
                    #cond);                                           \
            ++failures;                                               \
        }                                                             \
    } while (0)

static void init_device(rm_device *dev)
{
    *dev = (rm_device){0};
    nv_layout_caps *caps = &dev->profile.layout;
    caps->supported_fourccs[0] = DRM_FORMAT_NV12;
    caps->supported_fourccs[1] = DRM_FORMAT_NV21;
    caps->supported_fourccs[2] = DRM_FORMAT_P010;
    caps->supported_fourccs[3] = DRM_FORMAT_YUV444;
    caps->fourcc_count = 4;
    caps->pitch_alignment = 256;
    caps->row_alignment = 16;
    caps->plane_alignment = 0x1000;
    caps->allocation_alignment = 0x1000;
    caps->max_width = 4096;
    caps->max_height = 4096;
    pthread_mutex_init(&dev->rm_lock, NULL);
}

static VASurfaceAttrib int_attr(VASurfaceAttribType type, int32_t value)
{
    VASurfaceAttrib attr = {0};
    attr.type = type;
    attr.value.type = VAGenericValueTypeInteger;
    attr.value.value.i = value;
    return attr;
}

static void test_desc_parse(rm_device *dev)
{
    nv_surface_desc desc = {0};
    CHECK(nv_va_surface_desc_parse(dev, VA_RT_FORMAT_YUV420, 640, 360,
                                   NULL, 0, &desc) == VA_STATUS_SUCCESS);
    CHECK(desc.width == 640 && desc.height == 360);
    CHECK(desc.fourcc == DRM_FORMAT_NV12);
    CHECK(desc.usage ==
          (NV_SURFACE_USAGE_DECODE | NV_SURFACE_USAGE_REFERENCE));
    CHECK(desc.modifier == 0);

    VASurfaceAttrib attrs[4] = {0};
    attrs[0] = int_attr(VASurfaceAttribPixelFormat, VA_FOURCC_NV21);
    CHECK(nv_va_surface_desc_parse(dev, VA_RT_FORMAT_YUV420, 640, 360,
                                   attrs, 1, &desc) == VA_STATUS_SUCCESS);
    CHECK(desc.fourcc == DRM_FORMAT_NV21);

    attrs[0] = int_attr(VASurfaceAttribPixelFormat, VA_FOURCC_P010);
    CHECK(nv_va_surface_desc_parse(dev, VA_RT_FORMAT_YUV420, 640, 360,
                                   attrs, 1, &desc) ==
          VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT);
    attrs[0] = int_attr(VASurfaceAttribPixelFormat, VA_FOURCC_I420);
    CHECK(nv_va_surface_desc_parse(dev, VA_RT_FORMAT_YUV420, 640, 360,
                                   attrs, 1, &desc) ==
          VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT);
    attrs[0] = int_attr(VASurfaceAttribPixelFormat, VA_FOURCC_444P);
    CHECK(nv_va_surface_desc_parse(dev, VA_RT_FORMAT_YUV444, 640, 360,
                                   attrs, 1, &desc) == VA_STATUS_SUCCESS);
    CHECK(desc.fourcc == DRM_FORMAT_YUV444);

    uint64_t modifiers[] = {0x1234};
    VADRMFormatModifierList modifier_list = {
        .num_modifiers = 1,
        .modifiers = modifiers,
    };
    attrs[0] = (VASurfaceAttrib){
        .type = VASurfaceAttribDRMFormatModifiers,
        .value = {
            .type = VAGenericValueTypePointer,
            .value.p = &modifier_list,
        },
    };
    CHECK(nv_va_surface_desc_parse(dev, VA_RT_FORMAT_YUV420, 640, 360,
                                   attrs, 1, &desc) == VA_STATUS_SUCCESS);
    CHECK(desc.modifier == 0x1234);

    VADRMFormatModifierList bad_list = {
        .num_modifiers = 1,
        .modifiers = NULL,
    };
    attrs[0].value.value.p = &bad_list;
    CHECK(nv_va_surface_desc_parse(dev, VA_RT_FORMAT_YUV420, 640, 360,
                                   attrs, 1, &desc) ==
          VA_STATUS_ERROR_INVALID_PARAMETER);
    attrs[0].value.type = VAGenericValueTypeInteger;
    CHECK(nv_va_surface_desc_parse(dev, VA_RT_FORMAT_YUV420, 640, 360,
                                   attrs, 1, &desc) ==
          VA_STATUS_ERROR_INVALID_PARAMETER);

    attrs[0] = int_attr(VASurfaceAttribUsageHint,
                        VA_SURFACE_ATTRIB_USAGE_HINT_DISPLAY);
    CHECK(nv_va_surface_desc_parse(dev, VA_RT_FORMAT_YUV420, 640, 360,
                                   attrs, 1, &desc) == VA_STATUS_SUCCESS);
    CHECK((desc.usage & NV_SURFACE_USAGE_EXPORT) != 0);
    attrs[0] = int_attr(VASurfaceAttribUsageHint, 0);
    CHECK(nv_va_surface_desc_parse(dev, VA_RT_FORMAT_YUV420, 640, 360,
                                   attrs, 1, &desc) == VA_STATUS_SUCCESS);
    CHECK((desc.usage & NV_SURFACE_USAGE_EXPORT) == 0);

    attrs[0] = int_attr(VASurfaceAttribMemoryType,
                        VA_SURFACE_ATTRIB_MEM_TYPE_VA);
    CHECK(nv_va_surface_desc_parse(dev, VA_RT_FORMAT_YUV420, 640, 360,
                                   attrs, 1, &desc) == VA_STATUS_SUCCESS);
    attrs[0] = int_attr(VASurfaceAttribMemoryType,
                        VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME);
    CHECK(nv_va_surface_desc_parse(dev, VA_RT_FORMAT_YUV420, 640, 360,
                                   attrs, 1, &desc) ==
          VA_STATUS_ERROR_UNSUPPORTED_MEMORY_TYPE);
    attrs[0] = (VASurfaceAttrib){
        .type = VASurfaceAttribExternalBufferDescriptor,
        .value = {
            .type = VAGenericValueTypePointer,
            .value.p = NULL,
        },
    };
    CHECK(nv_va_surface_desc_parse(dev, VA_RT_FORMAT_YUV420, 640, 360,
                                   attrs, 1, &desc) ==
          VA_STATUS_ERROR_UNSUPPORTED_MEMORY_TYPE);

    attrs[0] = int_attr(VASurfaceAttribPixelFormat, -1);
    CHECK(nv_va_surface_desc_parse(dev, VA_RT_FORMAT_YUV420, 640, 360,
                                   attrs, 1, &desc) ==
          VA_STATUS_ERROR_INVALID_PARAMETER);

    CHECK(nv_va_surface_desc_parse(dev, VA_RT_FORMAT_YUV420, 0, 360,
                                   NULL, 0, &desc) ==
          VA_STATUS_ERROR_INVALID_PARAMETER);
    CHECK(nv_va_surface_desc_parse(dev, VA_RT_FORMAT_YUV422, 640, 360,
                                   NULL, 0, &desc) ==
          VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT);
    CHECK(nv_va_surface_desc_parse(dev, 0, 640, 360, NULL, 0, &desc) ==
          VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT);
    CHECK(nv_va_surface_desc_parse(dev, VA_RT_FORMAT_YUV420, 640, 360,
                                   NULL, 1, &desc) ==
          VA_STATUS_ERROR_INVALID_PARAMETER);
    CHECK(nv_va_surface_desc_parse(NULL, VA_RT_FORMAT_YUV420, 640, 360,
                                   NULL, 0, &desc) ==
          VA_STATUS_ERROR_INVALID_PARAMETER);
}

static void test_pool(rm_device *dev)
{
    nv_va_surface_pool pool = {0};
    CHECK(nv_va_surface_pool_init(&pool) == 0);

    VASurfaceID ids[3] = {0};
    CHECK(nv_va_surface_pool_create(&pool, dev, VA_RT_FORMAT_YUV420,
                                    640, 360, NULL, 0, 3, ids) ==
          VA_STATUS_SUCCESS);
    CHECK(pool.live == 3);
    CHECK(ids[0] != VA_INVALID_SURFACE && ids[1] != VA_INVALID_SURFACE &&
          ids[2] != VA_INVALID_SURFACE);
    CHECK(ids[0] != ids[1] && ids[1] != ids[2] && ids[0] != ids[2]);

    for (uint32_t i = 0; i < 3; ++i) {
        uint32_t index = ids[i] & 0xffffu;
        uint32_t generation = ids[i] >> 16;
        CHECK(generation != 0 && index < pool.capacity);
        nv_surface *surface = pool.slots[index].surface;
        CHECK(surface != NULL);
        CHECK(pool.slots[index].generation == generation);
        CHECK(surface->width == 640 && surface->height == 360);
        CHECK(surface->fourcc == DRM_FORMAT_NV12);
        CHECK(surface->usage ==
              (NV_SURFACE_USAGE_DECODE | NV_SURFACE_USAGE_REFERENCE));
        CHECK(surface->decode == NULL && surface->presentation == NULL);
    }

    uint64_t modifiers[] = {0xabcd};
    VADRMFormatModifierList modifier_list = {
        .num_modifiers = 1,
        .modifiers = modifiers,
    };
    VASurfaceAttrib attrs[2] = {
        int_attr(VASurfaceAttribPixelFormat, VA_FOURCC_NV12),
        {
            .type = VASurfaceAttribDRMFormatModifiers,
            .value = {
                .type = VAGenericValueTypePointer,
                .value.p = &modifier_list,
            },
        },
    };
    VASurfaceID modifier_id = 0;
    CHECK(nv_va_surface_pool_create(&pool, dev, VA_RT_FORMAT_YUV420,
                                    640, 360, attrs, 2, 1, &modifier_id) ==
          VA_STATUS_SUCCESS);
    CHECK(pool.live == 4);
    nv_surface *modifier_surface =
        pool.slots[modifier_id & 0xffffu].surface;
    CHECK(modifier_surface && modifier_surface->modifier == 0xabcd);
    CHECK(nv_va_surface_pool_destroy(&pool, &modifier_id, 1) ==
          VA_STATUS_SUCCESS);
    CHECK(pool.live == 3);

    VASurfaceID duplicate[2] = {ids[0], ids[0]};
    CHECK(nv_va_surface_pool_destroy(&pool, duplicate, 2) ==
          VA_STATUS_ERROR_INVALID_SURFACE);
    CHECK(pool.live == 3);
    VASurfaceID stale = ids[0] + (1u << 16);
    CHECK(nv_va_surface_pool_destroy(&pool, &stale, 1) ==
          VA_STATUS_ERROR_INVALID_SURFACE);
    CHECK(pool.live == 3);
    VASurfaceID invalid = VA_INVALID_SURFACE;
    CHECK(nv_va_surface_pool_destroy(&pool, &invalid, 1) ==
          VA_STATUS_ERROR_INVALID_SURFACE);
    CHECK(nv_va_surface_pool_destroy(&pool, NULL, 1) ==
          VA_STATUS_ERROR_INVALID_PARAMETER);
    CHECK(nv_va_surface_pool_destroy(&pool, NULL, 0) == VA_STATUS_SUCCESS);

    uint32_t old_index = ids[0] & 0xffffu;
    uint32_t old_generation = ids[0] >> 16;
    CHECK(nv_va_surface_pool_destroy(&pool, &ids[0], 1) ==
          VA_STATUS_SUCCESS);
    CHECK(pool.live == 2 && pool.slots[old_index].surface == NULL);

    VASurfaceID recreated = 0;
    CHECK(nv_va_surface_pool_create(&pool, dev, VA_RT_FORMAT_YUV420,
                                    640, 360, NULL, 0, 1, &recreated) ==
          VA_STATUS_SUCCESS);
    CHECK(pool.live == 3);
    CHECK((recreated & 0xffffu) == old_index);
    CHECK((recreated >> 16) != old_generation);
    CHECK(pool.slots[old_index].surface != NULL);

    VASurfaceID remaining[3] = {ids[1], ids[2], recreated};
    CHECK(nv_va_surface_pool_destroy(&pool, remaining, 3) ==
          VA_STATUS_SUCCESS);
    CHECK(pool.live == 0);
    CHECK(pool.slots[old_index].surface == NULL);

    CHECK(nv_va_surface_pool_create(&pool, dev, VA_RT_FORMAT_YUV420,
                                    10000, 360, NULL, 0, 1, &recreated) ==
          VA_STATUS_ERROR_RESOLUTION_NOT_SUPPORTED);
    CHECK(nv_va_surface_pool_create(&pool, dev, VA_RT_FORMAT_YUV420,
                                    640, 360, NULL, 0, 1, &recreated) ==
          VA_STATUS_SUCCESS);
    nv_va_surface_pool_fini(&pool);
}

static void test_nv12_presentation(void)
{
    rm_device dev = { .profile = { .kind = RM_PROFILE_PASCAL, .decoder = 0xc2b0 } };
    nv_driver drv = { .rm = &dev, .presentation = NV_PRESENTATION_FOREIGN };
    nv_surface surface = { .dev = &dev, .fourcc = DRM_FORMAT_NV12 };
    CHECK(!nv_va_native_nv12(&drv, &surface));
    CHECK(!nv_va_linear_nv12(&drv, &surface));

    dev.profile.copy_class = PASCAL_DMA_COPY_B;
    CHECK(nv_va_linear_nv12(&drv, &surface));
    CHECK(!nv_va_native_nv12(&drv, &surface));
    surface.fourcc = DRM_FORMAT_P010;
    CHECK(!nv_va_linear_nv12(&drv, &surface));

    surface.fourcc = DRM_FORMAT_NV12;
    drv.has_drm_info = true;
    drv.presentation = NV_PRESENTATION_OTHER_NVIDIA;
    CHECK(nv_va_linear_nv12(&drv, &surface));
    CHECK(!nv_va_native_nv12(&drv, &surface));
    dev.profile.copy_class = 0;
    CHECK(!nv_va_linear_nv12(&drv, &surface));
    dev.profile.copy_class = PASCAL_DMA_COPY_B;
    drv.presentation = NV_PRESENTATION_SAME_GPU;
    CHECK(nv_va_native_nv12(&drv, &surface));
    CHECK(!nv_va_linear_nv12(&drv, &surface));
}

int main(void)
{
    rm_device dev = {0};
    init_device(&dev);
    test_desc_parse(&dev);
    test_pool(&dev);
    test_nv12_presentation();
    pthread_mutex_destroy(&dev.rm_lock);

    if (failures) {
        fprintf(stderr, "va_surfaces: %d failure(s)\n", failures);
        return 1;
    }
    printf("va_surfaces: PASS\n");
    return 0;
}
