#include "rm/video_classes.h"

#include <drm_fourcc.h>
#include <stddef.h>
#include <classes/dma-copy/cla0b5.h>
#include <classes/dma-copy/clc1b5.h>
#include <classes/dma-copy/clcab5.h>

#include "copy.h"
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

/* Preferred classes first. The version selects the base codec capabilities,
 * while the format list and setup flags describe the implemented backend. */
#define SURFACES(size, list) .max_surface_size = size, .formats = list, .format_count = NV_ARRAY_SIZE(list)
const nv_video_class nv_video_classes[] = {
    {.decoder = NVCFB0_VIDEO_DECODER, .version = 11, SURFACES(8192, formats_blackwell),
     .video = {.native_nv12 = 9, .intra_top = true, .scratch_4dc = true, .wide_addresses = true,
               .extended_setup = true, .chroma_422 = true, .chroma_444 = true}},
    {.decoder = NVC9B0_VIDEO_DECODER, .version = 11, SURFACES(8192, formats_modern), .video.intra_top = true},
    {.decoder = NVC7B0_VIDEO_DECODER, .version = 11, SURFACES(8192, formats_modern), .video.intra_top = true},
    {.decoder = NVC6B0_VIDEO_DECODER, .version = 10, SURFACES(8192, formats_modern), .video.intra_top = true},
    {.decoder = NVB8B0_VIDEO_DECODER, .version = 10, SURFACES(8192, formats_modern), .video.intra_top = true},
    {.decoder = NVC4B0_VIDEO_DECODER, .version = 9, SURFACES(8192, formats_nv12)},
    {.decoder = NVC3B0_VIDEO_DECODER, .version = 9, SURFACES(8192, formats_nv12)},
    {.decoder = NVC2B0_VIDEO_DECODER, .version = 8, SURFACES(8192, formats_c2b0)},
    {.decoder = NVC1B0_VIDEO_DECODER, .version = 8, SURFACES(8192, formats_nv12)},
    {.decoder = GK104_MSVLD, .reconstruction = GK104_MSPDEC, .presentation = GF100_MSPPP, .version = 5, SURFACES(4096, formats_nv12)},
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

bool nvdec_class_supported(uint32_t cls) {
   for (const nv_video_class* video = nv_video_classes; video->decoder; ++video) {
      if (video->decoder == cls) {
         return !video->reconstruction;
      }
   }
   return false;
}
