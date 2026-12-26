#ifndef NV_RM_PROFILE_H
#define NV_RM_PROFILE_H

#include <stdbool.h>
#include <stdint.h>

typedef struct rm_device rm_device;

#define RM_MAX_CLASSES 256u
#define RM_MAX_ENGINES 128u

#define RM_MAX_VIDEO_VERSION 11u

/* Observed NVDEC packet and descriptor differences. */
typedef struct nvdec_config {
   uint8_t native_nv12; /* HEVC reserved6 and VP9 reserved5 */
   uint8_t vp9_extension;
   bool intra_top;
   bool scratch_4dc;
   bool wide_addresses; /* VP8 and AV1 two-word address packets */
   bool extended_setup; /* AV1 and high-bit-depth VP9 layout fields */
   bool vp9_firmware_parser;
   bool chroma_422; /* H.264 High 4:2:2 and HEVC Main 4:2:2 */
   bool chroma_444; /* HEVC Main 4:4:4 */
} nvdec_config;

enum rm_profile_kind {
   RM_PROFILE_NONE,
   RM_PROFILE_KEPLER,
   RM_PROFILE_PASCAL,
   RM_PROFILE_VOLTA,
   RM_PROFILE_TURING,
   RM_PROFILE_AMPERE,
   RM_PROFILE_HOPPER,
   RM_PROFILE_BLACKWELL,
};

/* Plain data selected from the advertised card capabilities. */
typedef struct rm_profile {
   enum rm_profile_kind kind;
   uint8_t video_version; /* PureVideo decode version 1-11; 0 unknown. */
   uint32_t fifo, usermode, decoder, engine, copy_class, copy_engine;
   uint32_t reconstruction_class; /* Separate MSPDEC channel on GK104. */
   uint32_t presentation_class;   /* Optional MSPPP channel on GK104. */
   nvdec_config video;
   bool virtual_ranges;
   const uint32_t* surface_fourccs;
   uint32_t surface_fourcc_count;
   uint32_t max_surface_width;
   uint32_t max_surface_height;
} rm_profile;

static inline bool rm_profile_supports_fourcc(const rm_profile* profile, uint32_t fourcc) {
   if (!profile || !profile->surface_fourccs) {
      return false;
   }
   for (uint32_t i = 0; i < profile->surface_fourcc_count; ++i) {
      if (profile->surface_fourccs[i] == fourcc) {
         return true;
      }
   }
   return false;
}

/* Snapshot of the device queries used for profile selection. */
typedef struct rm_capabilities {
   uint32_t classes[RM_MAX_CLASSES];
   uint32_t class_count;
   uint32_t engines[RM_MAX_ENGINES];
   uint32_t engine_count;
   uint32_t architecture;
   uint32_t implementation;
} rm_capabilities;

int rm_gpu_query_capabilities(rm_device* dev, rm_capabilities* out);
int rm_profile_select(const rm_capabilities* caps, rm_profile* out);
int rm_profile_query(rm_device* dev, rm_profile* out);

#endif
