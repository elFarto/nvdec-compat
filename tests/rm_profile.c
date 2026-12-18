#include "../src/compat/report.h"
#include "kepler.h"
#include <class/cla06f.h>
#include "channel.h"
#include <class/clc7b0.h>
#include "rm_profile.h"
#include "../src/compat/rm_channel_580.h"
#include <assert.h>
#include <class/clc06f.h>
#include <classes/dma-copy/clc1b5.h>
#include <class/clc1b0.h>
#include <class/clc2b0.h>
#include <class/clc56f.h>
#include <class/clc361.h>
#include <class/clc661.h>
#include <class/clca6f.h>
#include <class/clcfb0.h>

static const unsigned branches[] = { 580, 590, 595, 610, 615, 620 };

static void check_channel_layouts(void)
{
    /* Exercise both USERD ownership modes on both ABIs, even though the
     * two live machines only cover one combination each. */
    for (unsigned i = 0; i < 2; ++i) {
        NvHandle userd = i ? 0x42 : 0;
        NvU64 ring = 0x123456000ULL;
        union rm_channel_params params = {0};
        struct rm_channel_580 *old = rm_channel_init(&params, 595, 7, 8, ring, 64, userd, 0x13);
        assert(old->hObjectError == 7 && old->hObjectBuffer == 8);
        assert(old->gpFifoOffset == ring && old->gpFifoEntries == 64);
        assert(old->hUserdMemory[0] == userd && old->engineType == 0x13);
        NV_CHANNEL_ALLOC_PARAMS *cur = rm_channel_init(&params, 610, 7, 8, ring, 64, userd, 0x13);
        assert(cur->hObjectError == 7 && cur->hObjectBuffer == 8);
        assert(cur->gpFifoOffset == ring && cur->gpFifoEntries == 64);
        assert(cur->hUserdMemory[0] == userd && cur->engineType == 0x13);
        assert(!cur->hHandleVASpace && !cur->userdOffset[0]);
    }
    union rm_channel_params params = {0};
    assert(rm_channel_init(&params, 620, 1, 2, 3, 4, 5, 6) == &params.current);
    assert(params.current.engineType == 6 && params.current.hUserdMemory[0] == 5);
    assert(!rm_channel_init(&params, 999, 1, 2, 3, 4, 5, 6));
    /* Unsized trace allocations use the same branch mapping as submission. */
    for (size_t i = 0; i < sizeof branches / sizeof *branches; ++i) {
        bool legacy = branches[i] < 610;
        assert(rm_channel_abi_for_branch(branches[i]) ==
               (legacy ? RM_CHANNEL_580 : RM_CHANNEL_610));
        assert(rm_channel_uses_580(branches[i], 0) == legacy);
    }
    assert(rm_channel_uses_580(610, 0x170));
    assert(!rm_channel_uses_580(595, 0x178));
    /* R575 shares R580's channel layout but requires a 56-byte DMA map. */
    assert(rm_channel_abi_for_branch(575) == RM_CHANNEL_UNKNOWN);
    assert(rm_channel_abi_for_branch(600) == RM_CHANNEL_UNKNOWN);
}

static void check_ampere(void)
{
    struct gpu_info gpu = {
        .classes = { .numClasses = 3, .classList = {
            AMPERE_CHANNEL_GPFIFO_A, VOLTA_USERMODE_A, NVC7B0_VIDEO_DECODER } },
        .engines = { .engineCount = 1, .engineList = { NV2080_ENGINE_TYPE_NVDEC0 } },
    };
    struct rm_profile p = rm_select_profile(&gpu, 620);
    assert(p.fifo == AMPERE_CHANNEL_GPFIFO_A && p.usermode == VOLTA_USERMODE_A);
    assert(p.decoder == NVC7B0_VIDEO_DECODER && p.suite == RM_FULL_SUITE);
    assert(p.video.intra_top && !p.video.scratch_4dc && !p.video.vp9_firmware_parser);
    assert(!p.video.native_nv12 && !p.video.vp9_extension && !p.video.extended_setup);
    assert(!p.video.wide_addresses);
    assert(!rm_select_profile(&gpu, 575).suite);
    for (unsigned i = 0; i < 3; ++i) {
        NvU32 saved = gpu.classes.classList[i];
        gpu.classes.classList[i] = 0;
        assert(!rm_select_profile(&gpu, 620).suite);
        gpu.classes.classList[i] = saved;
    }
    gpu.engines.engineCount = 0;
    assert(!rm_select_profile(&gpu, 620).suite);

    /* Issue #2 AV1 binding on our subchannel 2 (CUVID uses 4). */
    struct nvdec_method methods[] = {
        { NVC9B0_SET_DRV_PIC_SETUP_OFFSET, 0x1200ab000ULL, NVDEC_ADDRESS },
        { 0x4dc, 0, NVDEC_SKIP },
        { NVC9B0_EXECUTE, 0, NVDEC_WORD },
    };
    uint32_t words[5];
    assert(nvdec_encode(&p.video, words, 4, methods, 3) == 4);
    assert(words[0] == 0x20014101 && words[1] == 0x01200ab0);
    assert(words[2] == 0x200140c0 && !words[3]);
    assert(nvdec_encode(&p.video, words, 3, methods, 3) == -ENOSPC);
    methods[0].value += 1ULL << 40;
    assert(nvdec_encode(&p.video, words, 5, methods, 3) == -EOVERFLOW);
    p.video.wide_addresses = true;
    assert(nvdec_encode(&p.video, words, 5, methods, 3) == 5);
    assert(words[0] == 0x60024101 && words[1] == 0x01200ab0 && words[2] == 1);
    methods[0].value++;
    assert(nvdec_encode(&p.video, words, 5, methods, 3) == -EINVAL);
}

static void check_ada(void)
{
    /* RTX 4080 SUPER (AD103): Ampere channel/usermode with the NVC9B0 decoder. */
    struct gpu_info gpu = {
        .classes = { .numClasses = 3, .classList = {
            AMPERE_CHANNEL_GPFIFO_A, VOLTA_USERMODE_A, NVC9B0_VIDEO_DECODER } },
        .engines = { .engineCount = 1, .engineList = { NV2080_ENGINE_TYPE_NVDEC0 } },
    };
    struct rm_profile p = rm_select_profile(&gpu, 620);
    assert(p.fifo == AMPERE_CHANNEL_GPFIFO_A && p.usermode == VOLTA_USERMODE_A);
    assert(p.decoder == NVC9B0_VIDEO_DECODER && p.suite == RM_FULL_SUITE);
    assert(p.video.intra_top && !p.video.scratch_4dc && !p.video.vp9_firmware_parser);
    assert(!p.video.native_nv12 && !p.video.vp9_extension && !p.video.extended_setup);
    assert(!p.video.wide_addresses);
    /* Ada must not fall through to the Ampere NVC7B0 profile. */
    assert(p.decoder != NVC7B0_VIDEO_DECODER);
    /* Every advertised class and the engine are required. */
    for (unsigned i = 0; i < 3; ++i) {
        NvU32 saved = gpu.classes.classList[i];
        gpu.classes.classList[i] = 0;
        assert(!rm_select_profile(&gpu, 620).suite);
        gpu.classes.classList[i] = saved;
    }
    gpu.engines.engineCount = 0;
    assert(!rm_select_profile(&gpu, 620).suite);
}

static void check_kepler(void)
{
    struct gpu_info gpu = {
        .arch = { .architecture = 0xe0, .implementation = 4 },
        .classes = { .numClasses = 3, .classList = {
            KEPLER_CHANNEL_GPFIFO_A, GK104_MSVLD, GK104_MSPDEC } },
        .engines = { .engineCount = 2, .engineList = {
            NV2080_ENGINE_TYPE_BSP, NV2080_ENGINE_TYPE_VP } },
    };
    struct rm_profile p = rm_select_profile(&gpu, 470);
    assert(p.suite == (RM_TEST_MPEG12 | RM_TEST_H264 | RM_TEST_VC1 | RM_TEST_MPEG4) &&
           p.decoder == GK104_MSVLD);
    assert(p.reconstruction_class == GK104_MSPDEC && !p.usermode && !p.copy_class);
    assert(!rm_select_profile(&gpu, 580).suite);
    union rm_channel_params params = {0};
    assert(rm_channel_init(&params, 470, 7, 8, 0x1000a0000ULL, 64, 0,
                           NV2080_ENGINE_TYPE_VP) == &params.legacy);
    assert(params.legacy.engineType == NV2080_ENGINE_TYPE_VP);
    gpu.engines.engineCount = 1;
    assert(!rm_select_profile(&gpu, 470).suite);
    gpu.engines.engineCount = 2;
    gpu.classes.numClasses = 2;
    assert(!rm_select_profile(&gpu, 470).suite);
}

int main(void)
{
    check_kepler();
    check_channel_layouts();
    check_ampere();
    check_ada();
    struct gpu_info gpu = {
        .arch = { .architecture = NV2080_CTRL_MC_ARCH_INFO_ARCHITECTURE_GB200,
                  .implementation = NV2080_CTRL_MC_ARCH_INFO_IMPLEMENTATION_GB205 },
        .classes = { .numClasses = 3, .classList = {
            HOPPER_USERMODE_A, NVCFB0_VIDEO_DECODER, BLACKWELL_CHANNEL_GPFIFO_B } },
        .engines = { .engineCount = 1, .engineList = { NV2080_ENGINE_TYPE_NVDEC0 } },
    };
    struct rm_profile p;
    for (unsigned i = 0; i < sizeof branches / sizeof *branches; ++i) {
        p = rm_select_profile(&gpu, branches[i]);
        assert(p.fifo == BLACKWELL_CHANNEL_GPFIFO_B && p.usermode == HOPPER_USERMODE_A);
        assert(p.suite == RM_FULL_SUITE && p.decoder == NVCFB0_VIDEO_DECODER);
        assert(p.video.wide_addresses && p.video.extended_setup);
        assert(p.video.native_nv12 == 9 && p.video.vp9_extension == 6);
        assert(p.video.intra_top && p.video.scratch_4dc && p.video.vp9_firmware_parser);
    }
    assert(!rm_select_profile(&gpu, 470).suite);
    /* Modern profiles use classes and engines for selection. */
    gpu.arch = (NV2080_CTRL_MC_GET_ARCH_INFO_PARAMS){0};
    assert(rm_select_profile(&gpu, 620).suite == RM_FULL_SUITE);
    p = rm_select_profile(&gpu, 999);
    assert(p.fifo == BLACKWELL_CHANNEL_GPFIFO_B && p.suite == RM_NO_CODECS);
    assert(!p.copy_class && !p.video.vp9_firmware_parser);
    gpu.engines.engineCount = 0;
    assert(!rm_select_profile(&gpu, 615).fifo);
    gpu.engines.engineCount = 1;
    gpu.classes.numClasses = 2;
    assert(!rm_select_profile(&gpu, 615).fifo);
    gpu.classes.numClasses = 3;
    gpu.classes.classList[0] = PASCAL_CHANNEL_GPFIFO_A;
    assert(rm_select_profile(&gpu, 620).suite == RM_NO_CODECS); /* missing C661 */
    gpu.classes.classList[3] = HOPPER_USERMODE_A;
    gpu.classes.classList[4] = NVC2B0_VIDEO_DECODER;
    gpu.classes.numClasses = 5;
    assert(rm_select_profile(&gpu, 580).decoder == NVCFB0_VIDEO_DECODER);

    gpu.classes.numClasses = 2;
    gpu.classes.classList[0] = PASCAL_CHANNEL_GPFIFO_A;
    gpu.classes.classList[1] = NVC1B0_VIDEO_DECODER;
    p = rm_select_profile(&gpu, 580);
    assert(p.fifo && p.decoder == NVC1B0_VIDEO_DECODER && p.suite == RM_NO_CODECS);
    gpu.classes.classList[2] = NVC2B0_VIDEO_DECODER;
    gpu.classes.numClasses = 3;
    assert(rm_select_profile(&gpu, 580).decoder == NVC2B0_VIDEO_DECODER);
    for (size_t i = 0; i < sizeof branches / sizeof *branches; ++i)
        assert(rm_select_profile(&gpu, branches[i]).suite == RM_COMMON_SUITE);
    p = rm_select_profile(&gpu, 580);
    assert(p.fifo == PASCAL_CHANNEL_GPFIFO_A && !p.usermode);
    assert(p.decoder == NVC2B0_VIDEO_DECODER);
    assert(!p.video.native_nv12 && !p.video.vp9_extension);
    assert(!p.video.intra_top && !p.video.scratch_4dc && !p.video.vp9_firmware_parser);
    assert(p.suite == (RM_TEST_MPEG12 | RM_TEST_H264 | RM_TEST_HEVC | RM_TEST_VP9_8 |
                       RM_TEST_VC1 | RM_TEST_MPEG4));
    assert(!p.copy_class);
    gpu.classes.classList[gpu.classes.numClasses++] = PASCAL_DMA_COPY_B;
    assert(!rm_select_profile(&gpu, 580).copy_class);
    gpu.engines.engineList[gpu.engines.engineCount++] = NV2080_ENGINE_TYPE_COPY0;
    assert(rm_select_profile(&gpu, 580).copy_class == PASCAL_DMA_COPY_B);
    p = rm_select_profile(&gpu, 999);
    assert(!p.copy_class);
    assert(p.fifo && p.suite == RM_NO_CODECS);
    gpu.classes.numClasses = 1;
    assert(!rm_select_profile(&gpu, 580).fifo);
}
