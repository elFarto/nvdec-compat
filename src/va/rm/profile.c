#include "profile.h"

#include <errno.h>
#include <string.h>

#include <drm_fourcc.h>

#include <class/cl2080.h>
#include <class/cla06f.h>
#include <class/clc06f.h>
#include <class/clc36f.h>
#include <class/clc361.h>
#include <class/clc46f.h>
#include <class/clc56f.h>
#include <class/clc661.h>
#include <class/clc86f.h>
#include <class/clca6f.h>
#include <classes/dma-copy/cla0b5.h>
#include <classes/dma-copy/clc1b5.h>
#include <classes/dma-copy/clcab5.h>
#include <ctrl/ctrl0080/ctrl0080gpu.h>
#include <ctrl/ctrl2080/ctrl2080gpu.h>
#include <ctrl/ctrl2080/ctrl2080mc.h>

#include "drm/fourcc.h"
#include "transport.h"
#include "video_classes.h"

_Static_assert(RM_MAX_CLASSES >= NV0080_CTRL_GPU_CLASSLIST_MAX_SIZE, "class snapshot size");
_Static_assert(RM_MAX_ENGINES >= NV2080_GPU_MAX_ENGINES_LIST_SIZE, "engine snapshot size");

static const uint32_t formats_kepler[] = {
    DRM_FORMAT_NV12,
};

static const uint32_t formats_pascal[] = {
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

static bool gpu_has_class(const rm_capabilities* caps, uint32_t cls) {
   for (uint32_t i = 0; i < caps->class_count; ++i) {
      if (caps->classes[i] == cls) {
         return true;
      }
   }
   return false;
}

static bool gpu_has_engine(const rm_capabilities* caps, uint32_t engine) {
   for (uint32_t i = 0; i < caps->engine_count; ++i) {
      if (caps->engines[i] == engine) {
         return true;
      }
   }
   return false;
}

static const uint32_t blackwell_classes[] = {
    BLACKWELL_CHANNEL_GPFIFO_B,
    HOPPER_USERMODE_A,
    NVCFB0_VIDEO_DECODER,
    0,
};

static const uint32_t blackwell_engines[] = {
    NV2080_ENGINE_TYPE_NVDEC0,
    0,
};

static const uint32_t hopper_classes[] = {
    HOPPER_CHANNEL_GPFIFO_A,
    HOPPER_USERMODE_A,
    NVB8B0_VIDEO_DECODER,
    0,
};

static const uint32_t ampere_c9b0_classes[] = {
    AMPERE_CHANNEL_GPFIFO_A,
    VOLTA_USERMODE_A,
    NVC9B0_VIDEO_DECODER,
    0,
};

static const uint32_t ampere_c7b0_classes[] = {
    AMPERE_CHANNEL_GPFIFO_A,
    VOLTA_USERMODE_A,
    NVC7B0_VIDEO_DECODER,
    0,
};

static const uint32_t ampere_c6b0_classes[] = {
    AMPERE_CHANNEL_GPFIFO_A,
    VOLTA_USERMODE_A,
    NVC6B0_VIDEO_DECODER,
    0,
};

static const uint32_t ampere_engines[] = {
    NV2080_ENGINE_TYPE_NVDEC0,
    0,
};

static const uint32_t volta_classes[] = {
    VOLTA_CHANNEL_GPFIFO_A,
    VOLTA_USERMODE_A,
    NVC3B0_VIDEO_DECODER,
    0,
};

static const uint32_t turing_classes[] = {
    TURING_CHANNEL_GPFIFO_A,
    VOLTA_USERMODE_A,
    NVC4B0_VIDEO_DECODER,
    0,
};

static const uint32_t pascal_c1b0_classes[] = {
    PASCAL_CHANNEL_GPFIFO_A,
    NVC1B0_VIDEO_DECODER,
    0,
};

static const uint32_t pascal_classes[] = {
    PASCAL_CHANNEL_GPFIFO_A,
    NVC2B0_VIDEO_DECODER,
    0,
};

static const uint32_t pascal_engines[] = {
    NV2080_ENGINE_TYPE_NVDEC0,
    0,
};

static const uint32_t kepler_classes[] = {
    KEPLER_CHANNEL_GPFIFO_A,
    GK104_MSVLD,
    GK104_MSPDEC,
    0,
};

static const uint32_t kepler_engines[] = {
    NV2080_ENGINE_TYPE_BSP,
    NV2080_ENGINE_TYPE_VP,
    0,
};

typedef struct profile_path {
   uint32_t architecture;   /* 0: any architecture */
   uint32_t implementation; /* 0: any implementation */
   const uint32_t* required_classes;
   const uint32_t* required_engines;
   uint32_t copy_class;
   uint32_t copy_engine; /* Preferred copy engine; 0 accepts any advertised copy engine. */
   rm_profile profile;
} profile_path;

static const profile_path profile_paths[] = {
    {
        .required_classes = blackwell_classes,
        .required_engines = blackwell_engines,
        .copy_class = BLACKWELL_DMA_COPY_B,
        .copy_engine = NV2080_ENGINE_TYPE_COPY0,
        .profile =
            {
                .kind = RM_PROFILE_BLACKWELL,
                .video_version = 11, /* VP11 */
                .fifo = BLACKWELL_CHANNEL_GPFIFO_B,
                .usermode = HOPPER_USERMODE_A,
                .decoder = NVCFB0_VIDEO_DECODER,
                .engine = NV2080_ENGINE_TYPE_NVDEC0,
                .virtual_ranges = true,
                .video =
                    {
                        .native_nv12 = 9,
                        .vp9_extension = 6,
                        .intra_top = true,
                        .scratch_4dc = true,
                        .wide_addresses = true,
                        .extended_setup = true,
                        .vp9_firmware_parser = true,
                        .chroma_422 = true,
                        .chroma_444 = true,
                    },
                .surface_fourccs = formats_blackwell,
                .surface_fourcc_count = NV_ARRAY_SIZE(formats_blackwell),
                .max_surface_width = 8192,
                .max_surface_height = 8192,
            },
    },
    {
        .required_classes = hopper_classes,
        .required_engines = ampere_engines,
        .profile =
            {
                .kind = RM_PROFILE_HOPPER,
                .video_version = 10, /* VP10 */
                .fifo = HOPPER_CHANNEL_GPFIFO_A,
                .usermode = HOPPER_USERMODE_A,
                .decoder = NVB8B0_VIDEO_DECODER,
                .engine = NV2080_ENGINE_TYPE_NVDEC0,
                .virtual_ranges = true,
                .video = {.intra_top = true},
                .surface_fourccs = formats_modern,
                .surface_fourcc_count = NV_ARRAY_SIZE(formats_modern),
                .max_surface_width = 8192,
                .max_surface_height = 8192,
            },
    },
    {
        .required_classes = ampere_c9b0_classes,
        .required_engines = ampere_engines,
        .profile =
            {
                .kind = RM_PROFILE_AMPERE,
                .video_version = 11, /* VP11 */
                .fifo = AMPERE_CHANNEL_GPFIFO_A,
                .usermode = VOLTA_USERMODE_A,
                .decoder = NVC9B0_VIDEO_DECODER,
                .engine = NV2080_ENGINE_TYPE_NVDEC0,
                .virtual_ranges = true,
                .video = {.intra_top = true},
                .surface_fourccs = formats_modern,
                .surface_fourcc_count = NV_ARRAY_SIZE(formats_modern),
                .max_surface_width = 8192,
                .max_surface_height = 8192,
            },
    },
    {
        .required_classes = ampere_c7b0_classes,
        .required_engines = ampere_engines,
        .profile =
            {
                .kind = RM_PROFILE_AMPERE,
                .video_version = 11, /* VP11 */
                .fifo = AMPERE_CHANNEL_GPFIFO_A,
                .usermode = VOLTA_USERMODE_A,
                .decoder = NVC7B0_VIDEO_DECODER,
                .engine = NV2080_ENGINE_TYPE_NVDEC0,
                .virtual_ranges = true,
                .video = {.intra_top = true},
                .surface_fourccs = formats_modern,
                .surface_fourcc_count = NV_ARRAY_SIZE(formats_modern),
                .max_surface_width = 8192,
                .max_surface_height = 8192,
            },
    },
    {
        .required_classes = ampere_c6b0_classes,
        .required_engines = ampere_engines,
        .profile =
            {
                .kind = RM_PROFILE_AMPERE,
                .video_version = 10, /* VP10 */
                .fifo = AMPERE_CHANNEL_GPFIFO_A,
                .usermode = VOLTA_USERMODE_A,
                .decoder = NVC6B0_VIDEO_DECODER,
                .engine = NV2080_ENGINE_TYPE_NVDEC0,
                .virtual_ranges = true,
                .video = {.intra_top = true},
                .surface_fourccs = formats_modern,
                .surface_fourcc_count = NV_ARRAY_SIZE(formats_modern),
                .max_surface_width = 8192,
                .max_surface_height = 8192,
            },
    },
    {
        .required_classes = turing_classes,
        .required_engines = ampere_engines,
        .profile =
            {
                .kind = RM_PROFILE_TURING,
                .video_version = 9, /* VP9, no AV1 */
                .fifo = TURING_CHANNEL_GPFIFO_A,
                .usermode = VOLTA_USERMODE_A,
                .decoder = NVC4B0_VIDEO_DECODER,
                .engine = NV2080_ENGINE_TYPE_NVDEC0,
                .virtual_ranges = true,
                .surface_fourccs = formats_pascal,
                .surface_fourcc_count = NV_ARRAY_SIZE(formats_pascal),
                .max_surface_width = 8192,
                .max_surface_height = 8192,
            },
    },
    {
        .required_classes = volta_classes,
        .required_engines = ampere_engines,
        .profile =
            {
                .kind = RM_PROFILE_VOLTA,
                .video_version = 9, /* VP9, no AV1 */
                .fifo = VOLTA_CHANNEL_GPFIFO_A,
                .usermode = VOLTA_USERMODE_A,
                .decoder = NVC3B0_VIDEO_DECODER,
                .engine = NV2080_ENGINE_TYPE_NVDEC0,
                .virtual_ranges = true,
                .surface_fourccs = formats_pascal,
                .surface_fourcc_count = NV_ARRAY_SIZE(formats_pascal),
                .max_surface_width = 8192,
                .max_surface_height = 8192,
            },
    },
    {
        .required_classes = pascal_c1b0_classes,
        .required_engines = pascal_engines,
        .profile =
            {
                .kind = RM_PROFILE_PASCAL,
                .video_version = 8, /* VP8 */
                .fifo = PASCAL_CHANNEL_GPFIFO_A,
                .decoder = NVC1B0_VIDEO_DECODER,
                .engine = NV2080_ENGINE_TYPE_NVDEC0,
                .virtual_ranges = true,
                .surface_fourccs = formats_pascal,
                .surface_fourcc_count = NV_ARRAY_SIZE(formats_pascal),
                .max_surface_width = 8192,
                .max_surface_height = 8192,
            },
    },
    {
        .required_classes = pascal_classes,
        .required_engines = pascal_engines,
        .copy_class = PASCAL_DMA_COPY_B,
        .copy_engine = NV2080_ENGINE_TYPE_COPY0,
        .profile =
            {
                .kind = RM_PROFILE_PASCAL,
                .video_version = 8, /* VP8 */
                .fifo = PASCAL_CHANNEL_GPFIFO_A,
                .decoder = NVC2B0_VIDEO_DECODER,
                .engine = NV2080_ENGINE_TYPE_NVDEC0,
                .virtual_ranges = true,
                .surface_fourccs = formats_c2b0,
                .surface_fourcc_count = NV_ARRAY_SIZE(formats_c2b0),
                .max_surface_width = 8192,
                .max_surface_height = 8192,
            },
    },
    {
        .architecture = 0xe0,
        .implementation = 4,
        .required_classes = kepler_classes,
        .required_engines = kepler_engines,
        .copy_class = KEPLER_DMA_COPY_A,
        /* GK104 reports COPY1/COPY2, not COPY0. */
        .copy_engine = 0,
        .profile =
            {
                .kind = RM_PROFILE_KEPLER,
                .video_version = 5, /* VP5 */
                .fifo = KEPLER_CHANNEL_GPFIFO_A,
                .decoder = GK104_MSVLD,
                .engine = NV2080_ENGINE_TYPE_BSP,
                .reconstruction_class = GK104_MSPDEC,
                .virtual_ranges = false,
                .surface_fourccs = formats_kepler,
                .surface_fourcc_count = NV_ARRAY_SIZE(formats_kepler),
                .max_surface_width = 4096,
                .max_surface_height = 4096,
            },
    },
};

static bool path_available(const rm_capabilities* caps, const profile_path* path) {
   for (const uint32_t* cls = path->required_classes; cls && *cls; ++cls) {
      if (!gpu_has_class(caps, *cls)) {
         return false;
      }
   }
   for (const uint32_t* engine = path->required_engines; engine && *engine; ++engine) {
      if (!gpu_has_engine(caps, *engine)) {
         return false;
      }
   }
   return true;
}

static uint32_t select_copy_engine(const rm_capabilities* caps, uint32_t preferred) {
   if (preferred && gpu_has_engine(caps, preferred)) {
      return preferred;
   }
   for (uint32_t i = 0; i < caps->engine_count; ++i) {
      if (NV2080_ENGINE_TYPE_IS_COPY(caps->engines[i])) {
         return caps->engines[i];
      }
   }
   return 0;
}

int rm_profile_select(const rm_capabilities* caps, rm_profile* out) {
   if (!caps || !out) {
      return -EINVAL;
   }
   *out = (rm_profile){0};

   for (size_t i = 0; i < sizeof profile_paths / sizeof *profile_paths; ++i) {
      const profile_path* path = &profile_paths[i];
      if (path->architecture && caps->architecture != path->architecture) {
         continue;
      }
      if (path->implementation && caps->implementation != path->implementation) {
         continue;
      }
      if (!path_available(caps, path)) {
         continue;
      }
      *out = path->profile;
      if (path->copy_class && gpu_has_class(caps, path->copy_class)) {
         uint32_t copy_engine = select_copy_engine(caps, path->copy_engine);
         if (copy_engine) {
            out->copy_class = path->copy_class;
            out->copy_engine = copy_engine;
         }
      }
      if (out->reconstruction_class && gpu_has_class(caps, GF100_MSPPP) && gpu_has_engine(caps, NV2080_ENGINE_TYPE_PPP)) {
         out->presentation_class = GF100_MSPPP;
      }
      return 0;
   }
   return -ENOTSUP;
}

int rm_gpu_query_capabilities(rm_device* dev, rm_capabilities* out) {
   if (!dev || !out) {
      return -EINVAL;
   }
   *out = (rm_capabilities){0};

   NV2080_CTRL_MC_GET_ARCH_INFO_PARAMS arch = {0};
   int rc = rm_control(dev, dev->subdevice, NV2080_CTRL_CMD_MC_GET_ARCH_INFO, &arch, sizeof arch);
   if (rc) {
      return rc;
   }
   out->architecture = arch.architecture;
   out->implementation = arch.implementation;

   NV0080_CTRL_GPU_GET_CLASSLIST_V2_PARAMS classes = {0};
   rc = rm_control(dev, dev->device, NV0080_CTRL_CMD_GPU_GET_CLASSLIST_V2, &classes, sizeof classes);
   if (rc) {
      /* The legacy query uses an output pointer in its parameter block. */
      NV0080_CTRL_GPU_GET_CLASSLIST_PARAMS legacy = {
          .numClasses = NV0080_CTRL_GPU_CLASSLIST_MAX_SIZE,
          .classList = (NvP64)classes.classList,
      };
      rc = rm_control(dev, dev->device, NV0080_CTRL_CMD_GPU_GET_CLASSLIST, &legacy, sizeof legacy);
      classes.numClasses = legacy.numClasses;
   }
   if (rc) {
      return rc;
   }
   uint32_t class_count = classes.numClasses;
   if (class_count > NV0080_CTRL_GPU_CLASSLIST_MAX_SIZE) {
      class_count = NV0080_CTRL_GPU_CLASSLIST_MAX_SIZE;
   }
   for (uint32_t i = 0; i < class_count; ++i) {
      out->classes[out->class_count++] = classes.classList[i];
   }

   NV2080_CTRL_GPU_GET_ENGINES_V2_PARAMS engines = {0};
   rc = rm_control(dev, dev->subdevice, NV2080_CTRL_CMD_GPU_GET_ENGINES_V2, &engines, sizeof engines);
   if (rc) {
      NV2080_CTRL_GPU_GET_ENGINES_PARAMS legacy = {
          .engineCount = NV2080_GPU_MAX_ENGINES_LIST_SIZE,
          .engineList = (NvP64)engines.engineList,
      };
      rc = rm_control(dev, dev->subdevice, NV2080_CTRL_CMD_GPU_GET_ENGINES, &legacy, sizeof legacy);
      engines.engineCount = legacy.engineCount;
   }
   if (rc) {
      return rc;
   }
   uint32_t engine_count = engines.engineCount;
   if (engine_count > NV2080_GPU_MAX_ENGINES_LIST_SIZE) {
      engine_count = NV2080_GPU_MAX_ENGINES_LIST_SIZE;
   }
   for (uint32_t i = 0; i < engine_count; ++i) {
      out->engines[out->engine_count++] = engines.engineList[i];
   }

   return 0;
}

int rm_profile_query(rm_device* dev, rm_profile* out) {
   if (!dev || !out) {
      return -EINVAL;
   }
   rm_capabilities caps = {0};
   int rc = rm_gpu_query_capabilities(dev, &caps);
   if (rc) {
      return rc;
   }
   return rm_profile_select(&caps, out);
}
