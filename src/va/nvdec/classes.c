#include "rm/video_classes.h"

#include <drm_fourcc.h>
#include <stddef.h>
#include <classes/dma-copy/cla0b5.h>
#include <classes/dma-copy/clc1b5.h>
#include <classes/dma-copy/clcab5.h>

#include "copy.h"
#include "nvdec.h"
#include "drm/fourcc.h"

static const uint32_t formats_nv12[] = {
    DRM_FORMAT_NV12,
};

static const uint32_t formats_c2b0[] = {
    DRM_FORMAT_NV12, DRM_FORMAT_P010, DRM_FORMAT_P012,
};

static const uint32_t formats_modern[] = {
    DRM_FORMAT_NV12, DRM_FORMAT_NV21, DRM_FORMAT_NV16, DRM_FORMAT_NV61, DRM_FORMAT_P010,
    DRM_FORMAT_P012, DRM_FORMAT_P016, DRM_FORMAT_P210, DRM_FORMAT_YUV420, DRM_FORMAT_YUV444,
};

static const uint32_t formats_blackwell[] = {
    DRM_FORMAT_NV12, DRM_FORMAT_NV21, DRM_FORMAT_NV16, DRM_FORMAT_NV61, DRM_FORMAT_P010, DRM_FORMAT_P012,
    DRM_FORMAT_P016, DRM_FORMAT_P210, DRM_FORMAT_P212, DRM_FORMAT_NV24, DRM_FORMAT_P410, DRM_FORMAT_P412,
    DRM_FORMAT_YUV420, DRM_FORMAT_YUV444, DRM_FORMAT_S416,
};

#define NV_ARRAY_SIZE(a) (sizeof(a) / sizeof *(a))

/* Preferred classes first. Keep allocation limits separate from coded picture limits. */
#define SURFACES(size, list) .max_surface_size = size, .formats = list, .format_count = NV_ARRAY_SIZE(list)
const nv_video_class nv_video_classes[] = {
    {.decoder = NVCFB0_VIDEO_DECODER, SURFACES(8192, formats_blackwell)},
    {.decoder = NVC9B0_VIDEO_DECODER, SURFACES(8192, formats_modern)},
    {.decoder = NVC7B0_VIDEO_DECODER, SURFACES(8192, formats_modern)},
    {.decoder = NVC6B0_VIDEO_DECODER, SURFACES(8192, formats_modern)},
    {.decoder = NVB8B0_VIDEO_DECODER, SURFACES(8192, formats_modern)},
    {.decoder = NVC4B0_VIDEO_DECODER, SURFACES(8192, formats_nv12)},
    {.decoder = NVC3B0_VIDEO_DECODER, SURFACES(8192, formats_nv12)},
    {.decoder = NVC2B0_VIDEO_DECODER, SURFACES(8192, formats_c2b0)},
    {.decoder = NVC1B0_VIDEO_DECODER, SURFACES(4096, formats_nv12)},
    {.decoder = GK104_MSVLD, .reconstruction = GK104_MSPDEC, .presentation = GF100_MSPPP, SURFACES(4096, formats_nv12)},
    {0},
};
#undef SURFACES

const uint32_t nv_copy_classes[] = {BLACKWELL_DMA_COPY_B, PASCAL_DMA_COPY_B, KEPLER_DMA_COPY_A, 0};

bool nv_copy_class_supported(uint32_t cls) {
   for (const uint32_t* copy = nv_copy_classes; *copy; ++copy) {
      if (*copy == cls) {
         return true;
      }
   }
   return false;
}

const nv_video_class* nv_video_class_find(uint32_t cls) {
   for (const nv_video_class* video = nv_video_classes; video->decoder; ++video) {
      if (video->decoder == cls) {
         return video;
      }
   }
   return NULL;
}

bool nvdec_class_supported(uint32_t cls) {
   const nv_video_class* video = nv_video_class_find(cls);
   return video && !video->reconstruction;
}

const nvdec_features* nvdec_features_for_class(uint32_t decoder) {
   static const nvdec_features base = {0};
   static const nvdec_features intra = {.intra_top = true};
   static const nvdec_features extended = {
       .new_h264 = true,
       .extended_setup = true,
       .wide_addresses = true,
       .scratch_4dc = true,
       .intra_top = true,
       .always_set_display = true,
       .layout_8bit = 9,
       .layout_high_depth = 2,
   };
   switch (decoder) {
      case NVCFB0_VIDEO_DECODER:
         return &extended;
      case NVB8B0_VIDEO_DECODER:
      case NVC6B0_VIDEO_DECODER:
      case NVC7B0_VIDEO_DECODER:
      case NVC9B0_VIDEO_DECODER:
         return &intra;
      default:
         return &base;
   }
}
