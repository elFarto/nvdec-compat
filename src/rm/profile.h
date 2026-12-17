#ifndef NV_RM_PROFILE_H
#define NV_RM_PROFILE_H

#include <stdbool.h>
#include <stdint.h>

#include "../drm/layout.h"

typedef struct rm_device rm_device;

#define RM_MAX_CLASSES 256u
#define RM_MAX_ENGINES 128u

/* Enabled direct tests, independent of the hardware capability bits. */
enum rm_suite {
    RM_NO_CODECS = 0,
    RM_TEST_MPEG12 = 1u << 0,
    RM_TEST_H264 = 1u << 1,
    RM_TEST_HEVC = 1u << 2,
    RM_TEST_VP9_8 = 1u << 3,
    RM_TEST_VC1 = 1u << 4,
    RM_TEST_MPEG4 = 1u << 5,
    RM_TEST_VP9_HIGH = 1u << 6,
    RM_TEST_VP8 = 1u << 7,
    RM_TEST_AV1 = 1u << 8,
    RM_COMMON_SUITE = RM_TEST_MPEG12 | RM_TEST_H264 | RM_TEST_HEVC | RM_TEST_VP9_8 |
                      RM_TEST_VC1 | RM_TEST_MPEG4,
    RM_FULL_SUITE = RM_COMMON_SUITE | RM_TEST_VP9_HIGH | RM_TEST_VP8 | RM_TEST_AV1,
};

/* Observed NVDEC packet and descriptor differences. */
typedef struct nvdec_config {
    uint8_t native_nv12; /* HEVC reserved6 and VP9 reserved5 */
    uint8_t vp9_extension;
    bool intra_top;
    bool scratch_4dc;
    bool wide_addresses; /* VP8 and AV1 two-word address packets */
    bool extended_setup; /* AV1 and high-bit-depth VP9 layout fields */
    bool vp9_firmware_parser;
} nvdec_config;

enum rm_profile_kind {
    RM_PROFILE_NONE,
    RM_PROFILE_KEPLER,
    RM_PROFILE_PASCAL,
    RM_PROFILE_AMPERE,
    RM_PROFILE_BLACKWELL,
};

/* Plain data selected from the advertised card capabilities. */
typedef struct rm_profile {
    enum rm_profile_kind kind;
    uint32_t fifo, usermode, decoder, engine, copy_class;
    uint32_t reconstruction_class; /* Separate MSPDEC channel on GK104. */
    nvdec_config video;
    enum rm_suite suite;
    bool virtual_ranges;
    nv_layout_caps layout;
} rm_profile;

/* Snapshot of the device queries used for profile selection. */
typedef struct rm_capabilities {
    uint32_t classes[RM_MAX_CLASSES];
    uint32_t class_count;
    uint32_t engines[RM_MAX_ENGINES];
    uint32_t engine_count;
    uint32_t architecture;
    uint32_t implementation;
} rm_capabilities;

enum rm_branch_family {
    RM_BRANCH_NONE,
    RM_BRANCH_470,
    RM_BRANCH_580,
    RM_BRANCH_610,
};

enum rm_branch_family rm_branch_family(uint32_t branch);

int rm_gpu_query_capabilities(rm_device *dev, rm_capabilities *out);
int rm_profile_select(uint32_t branch, const rm_capabilities *caps,
                      rm_profile *out);
int rm_profile_query(rm_device *dev, rm_profile *out);

#endif
