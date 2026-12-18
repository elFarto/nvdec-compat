#include "rm_profile.h"
#include "rm_channel_580.h"
#include "report.h"
#include "../nvdec_classes.h"
#include <class/clc06f.h>
#include <class/cla06f.h>
#include "kepler.h"
#include <classes/dma-copy/clc1b5.h>
#include <class/clc56f.h>
#include <class/clc361.h>
#include <class/clc661.h>
#include <class/clca6f.h>

/* Prefer a complete, implemented channel and decoder combination.
 * Never infer a firmware protocol from a numerically similar class. */
static const struct rm_profile paths[] = {
    {
        .fifo = BLACKWELL_CHANNEL_GPFIFO_B, .usermode = HOPPER_USERMODE_A,
        .decoder = NVCFB0_VIDEO_DECODER, .engine = NV2080_ENGINE_TYPE_NVDEC0,
        .suite = RM_FULL_SUITE,
        .video = {
            .native_nv12 = 9, .vp9_extension = 6,
            .intra_top = true, .scratch_4dc = true,
            .wide_addresses = true, .extended_setup = true, .vp9_firmware_parser = true,
        },
    },
    {
        /* RTX 4080 SUPER (AD103). Same channel/usermode and video config as
         * Ampere, but the decoder class is NVC9B0 rather than NVC7B0. */
        .fifo = AMPERE_CHANNEL_GPFIFO_A, .usermode = VOLTA_USERMODE_A,
        .decoder = NVC9B0_VIDEO_DECODER, .engine = NV2080_ENGINE_TYPE_NVDEC0,
        .suite = RM_FULL_SUITE,
        .video = { .intra_top = true },
    },
    {
        /* RTX 3090, issue #2. Application 9 for all VP9 depths. */
        .fifo = AMPERE_CHANNEL_GPFIFO_A, .usermode = VOLTA_USERMODE_A,
        .decoder = NVC7B0_VIDEO_DECODER, .engine = NV2080_ENGINE_TYPE_NVDEC0,
        .suite = RM_FULL_SUITE,
        .video = { .intra_top = true },
    },
    {
        .fifo = PASCAL_CHANNEL_GPFIFO_A, .decoder = NVC2B0_VIDEO_DECODER,
        .engine = NV2080_ENGINE_TYPE_NVDEC0, .suite = RM_COMMON_SUITE,
    },
};

static bool gpu_has_class(const struct gpu_info *info, NvU32 cls)
{
    for (unsigned i = 0; i < info->classes.numClasses; ++i)
        if (info->classes.classList[i] == cls)
            return true;
    return false;
}

static bool gpu_has_engine(const struct gpu_info *gpu, NvU32 engine)
{
    for (unsigned i = 0; i < gpu->engines.engineCount; ++i)
        if (gpu->engines.engineList[i] == engine)
            return true;
    return false;
}

static bool available(const struct gpu_info *gpu, const struct rm_profile *profile)
{
    if (!gpu_has_class(gpu, profile->fifo) || !gpu_has_class(gpu, profile->decoder) ||
        (profile->usermode && !gpu_has_class(gpu, profile->usermode)))
        return false;
    return gpu_has_engine(gpu, profile->engine);
}

struct rm_profile rm_select_profile(const struct gpu_info *gpu, unsigned branch)
{
    if (branch == 470 && gpu->arch.architecture == 0xe0 && gpu->arch.implementation == 4 &&
        gpu_has_class(gpu, KEPLER_CHANNEL_GPFIFO_A) && gpu_has_class(gpu, GK104_MSVLD) &&
        gpu_has_class(gpu, GK104_MSPDEC) && gpu_has_engine(gpu, NV2080_ENGINE_TYPE_BSP) &&
        gpu_has_engine(gpu, NV2080_ENGINE_TYPE_VP))
        return (struct rm_profile){
            .fifo = KEPLER_CHANNEL_GPFIFO_A, .decoder = GK104_MSVLD,
            .engine = NV2080_ENGINE_TYPE_BSP, .reconstruction_class = GK104_MSPDEC,
            .suite = RM_TEST_MPEG12 | RM_TEST_H264 | RM_TEST_VC1 | RM_TEST_MPEG4,
        };
    /* R470 has only been exercised with the split GK104 path. */
    if (branch == 470)
        return (struct rm_profile){0};
    for (size_t i = 0; i < sizeof paths / sizeof *paths; ++i) {
        if (!available(gpu, &paths[i]))
            continue;
        struct rm_profile p = paths[i];
        if (rm_channel_abi_for_branch(branch) == RM_CHANNEL_UNKNOWN)
            return (struct rm_profile){ .fifo = p.fifo, .usermode = p.usermode,
                                        .decoder = p.decoder, .engine = p.engine };
        if (p.fifo == PASCAL_CHANNEL_GPFIFO_A && gpu_has_class(gpu, PASCAL_DMA_COPY_B) &&
            gpu_has_engine(gpu, NV2080_ENGINE_TYPE_COPY0))
            p.copy_class = PASCAL_DMA_COPY_B;
        return p;
    }

    /* Report other advertised decoder classes without enabling submission. */
    struct rm_profile candidate = { .engine = NV2080_ENGINE_TYPE_NVDEC0 };
    if (gpu_has_class(gpu, PASCAL_CHANNEL_GPFIFO_A)) {
        candidate.fifo = PASCAL_CHANNEL_GPFIFO_A;
        for (size_t i = 0; i < sizeof vdpau_580_decoders / sizeof *vdpau_580_decoders; ++i) {
            candidate.decoder = vdpau_580_decoders[i];
            if (available(gpu, &candidate))
                return candidate;
        }
    }
    return (struct rm_profile){0};
}
