#include "report.h"
#include "../common/nvdec_caps.h"
#include "../nvdec_classes.h"
#include <stdio.h>
#include <ctrl/ctrl0080/ctrl0080nvdec.h>
#include <ctrl/ctrl2080/ctrl2080gsp.h>

static void print_list(const char *label, const NvU32 *values, unsigned count, int rc)
{
    printf("  %s", label);
    if (rc) {
        printf(" unavailable (%s)\n", rm_error(rc));
        return;
    }
    printf("[%u]", count);
    for (unsigned i = 0; i < count; ++i) {
        if (i && i % 20 == 0)
            printf("\n    ");
        printf(" %04x", values[i]);
    }
    putchar('\n');
}

/* R580 ctrl2080gpu.h includes a Unicode alternative in the name union.
 * The ASCII request and result occupy the same prefix in both layouts. */
struct gpu_name_before_595 {
    NvU32 flags;
    union {
        NvU8 ascii[NV2080_GPU_MAX_NAME_STRING_LENGTH];
        NvU16 unicode[NV2080_GPU_MAX_NAME_STRING_LENGTH];
    } text;
};
_Static_assert(sizeof(struct gpu_name_before_595) == 0x84, "R580 name ABI");
_Static_assert(sizeof(NV2080_CTRL_GPU_GET_NAME_STRING_PARAMS) == 0x44 &&
               offsetof(NV2080_CTRL_GPU_GET_NAME_STRING_PARAMS, gpuNameString.ascii) ==
               offsetof(struct gpu_name_before_595, text.ascii), "R595+ ASCII name prefix");

/* libvdpau_nvidia 615.78.08, profile table at 0x67740 and limits at
 * 0x1ebd0. Width and height have the same maximum. A zero bit means
 * there is no entry for this VDPAU profile in the recovered table. */
static const struct {
    unsigned id;
    const char *name;
    uint32_t bit;
    unsigned level, dimension, macroblocks;
} profiles[] = {
    {   0, "MPEG1",                      0x00004,   0, 4096,  65536 },
    {   1, "MPEG2_SIMPLE",               0x00008,   3, 4096,  65536 },
    {   2, "MPEG2_MAIN",                 0x00008,   3, 4096,  65536 },
    {   6, "H264_BASELINE",              0x00001,  51, 4096,  65536 },
    {   7, "H264_MAIN",                  0x00001,  51, 4096,  65536 },
    {   8, "H264_HIGH",                  0x00001,  51, 4096,  65536 },
    {   9, "VC1_SIMPLE",                 0x00010,   1, 2048,   8190 },
    {  10, "VC1_MAIN",                   0x00020,   2, 2048,   8190 },
    {  11, "VC1_ADVANCED",               0x00040,   4, 2048,   8190 },
    {  12, "MPEG4_PART2_SP",             0x00080,   3, 2048,   8192 },
    {  13, "MPEG4_PART2_ASP",            0x00080,   5, 2048,   8192 },
    {  14, "DIVX4_QMOBILE",              0x00100,   0, 2048,   8192 },
    {  15, "DIVX4_MOBILE",               0x00100,   0, 2048,   8192 },
    {  16, "DIVX4_HOME_THEATER",         0x00100,   0, 2048,   8192 },
    {  17, "DIVX4_HD_1080P",             0x00100,   0, 2048,   8192 },
    {  18, "DIVX5_QMOBILE",              0x00200,   0, 2048,   8192 },
    {  19, "DIVX5_MOBILE",               0x00200,   0, 2048,   8192 },
    {  20, "DIVX5_HOME_THEATER",         0x00200,   0, 2048,   8192 },
    {  21, "DIVX5_HD_1080P",             0x00200,   0, 2048,   8192 },
    {  22, "H264_CONSTRAINED_BASELINE",  0x00001,  51, 4096,  65536 },
    {  23, "H264_EXTENDED",              0x00001,  51, 4096,  65536 },
    {  24, "H264_PROGRESSIVE_HIGH",      0x00001,  51, 4096,  65536 },
    {  25, "H264_CONSTRAINED_HIGH",      0x00001,  51, 4096,  65536 },
    {  26, "H264_HIGH_444_PREDICTIVE",   0x00001,  51, 4096,  65536 },
    { 100, "HEVC_MAIN",                  0x01000, 153, 8192, 262144 },
    { 101, "HEVC_MAIN_10",               0x01000, 153, 8192, 262144 },
    { 102, "HEVC_MAIN_STILL",            0x00000,   0,    0,      0 },
    { 103, "HEVC_MAIN_12",               0x04000, 153, 8192, 262144 },
    { 104, "HEVC_MAIN_444",              0x02000, 153, 8192, 262144 },
    { 105, "HEVC_MAIN_444_10",           0x02000, 153, 8192, 262144 },
    { 106, "HEVC_MAIN_444_12",           0x02000, 153, 8192, 262144 },
    {  27, "VP9_PROFILE_0",              0x00800,   1, 8192, 262144 },
    {  28, "VP9_PROFILE_1",              0x00000,   0,    0,      0 },
    {  29, "VP9_PROFILE_2",              0x08000,   1, 8192, 262144 },
    {  30, "VP9_PROFILE_3",              0x00000,   0,    0,      0 },
    { 107, "AV1_MAIN",                   0x10000,  16, 8192, 262144 },
    { 108, "AV1_HIGH",                   0x00000,   0,    0,      0 },
    { 109, "AV1_PROFESSIONAL",           0x00000,   0,    0,      0 },
};

/* GPU init at 0x2c3xx builds the mask at GPU+0x60. The additional
 * GPU+0x1c filter is unknown. Never use these estimates to gate tests. */
static uint32_t decoder_mask(uint32_t arch, const NvU8 *caps)
{
    uint32_t mask = 0xffd;
    if (nvdec_caps_h264_disabled(caps))
        mask &= ~1u;  /* H.264 */
    if (!nvdec_caps_hevc_disabled(caps))
        mask |= 0x7000;  /* HEVC */
    if (nvdec_caps_vp9_high_supported(caps))
        mask |= 0x8000;  /* VP9 profile 2 */
    if (arch > NV2080_CTRL_MC_ARCH_INFO_ARCHITECTURE_GA100)
        mask |= 0x10000;  /* AV1 Main */
    return mask;
}

static void report_profiles(const struct gpu_info *info, const NvU8 *caps, bool details)
{
    uint32_t arch = info->arch.architecture;
    bool have_decoder = false;
    for (unsigned i = 0; i < info->classes.numClasses; ++i)
        have_decoder |= decoder_class(info->classes.classList[i]);
    if (!have_decoder || arch < NV2080_CTRL_MC_ARCH_INFO_ARCHITECTURE_TU100) {
        if (details)
            puts("  VDPAU prediction unavailable (requires a known NVDEC class and architecture >= 0x160)");
        return;
    }

    uint32_t mask = decoder_mask(arch, caps);
    printf("  VDPAU predicted mask=0x%05x (GPU+0x60 only)\n", mask);
    if (!details)
        return;

    puts("   ID  VDPAU profile             level  max MBs  width height");
    for (size_t i = 0; i < sizeof profiles / sizeof *profiles; ++i) {
        printf("  %3u  %-25s", profiles[i].id, profiles[i].name);
        if (profiles[i].bit & mask)
            printf(" %5u %8u %6u %6u\n", profiles[i].level, profiles[i].macroblocks,
                   profiles[i].dimension, profiles[i].dimension);
        else
            puts(profiles[i].bit ? " masked" : " no table entry");
    }
}

void report_gpu(const struct rm_device *rm, struct gpu_info *info, bool details)
{
    const nv_ioctl_card_info_t *card = &rm->card;
    const nv_pci_info_t *pci = &card->pci_info;
    struct gpu_name_before_595 name = {0};
    NvU32 bytes = rm->major_version < 595 ? sizeof name : sizeof(NV2080_CTRL_GPU_GET_NAME_STRING_PARAMS);
    int rc = rm_control(rm, rm->subdevice,
                        NV2080_CTRL_CMD_GPU_GET_NAME_STRING, &name, bytes);
    name.text.ascii[sizeof name.text.ascii - 1] = 0;
    printf("GPU %u %04x:%02x:%02x.%u [%04x:%04x] id=%08x rm-instance=%u %s\n",
           card->minor_number, pci->domain, pci->bus, pci->slot, pci->function,
           pci->vendor_id, pci->device_id, card->gpu_id, rm->device_instance,
           rc ? "name unavailable" : (const char *)name.text.ascii);
    rc = rm_control(rm, rm->subdevice, NV2080_CTRL_CMD_MC_GET_ARCH_INFO,
                    &info->arch, sizeof info->arch);
    if (rc) {
        printf("  architecture unavailable (%s)\n", rm_error(rc));
        info->arch = (NV2080_CTRL_MC_GET_ARCH_INFO_PARAMS){0};
    } else {
        printf("  arch=%#x impl=%#x rev=%#x subrev=%#x\n", info->arch.architecture,
               info->arch.implementation, info->arch.revision, info->arch.subRevision);
    }
    NV2080_CTRL_GSP_GET_FEATURES_PARAMS gsp = {0};
    rc = rm_control(rm, rm->subdevice, NV2080_CTRL_CMD_GSP_GET_FEATURES, &gsp, sizeof gsp);
    if (!rc && gsp.bValid)
        printf("  gsp=%.*s features=%#x\n", (int)sizeof gsp.firmwareVersion,
               (const char *)gsp.firmwareVersion, gsp.gspFeatures);
    rc = rm_control(rm, rm->device, NV0080_CTRL_CMD_GPU_GET_CLASSLIST_V2,
                    &info->classes, sizeof info->classes);
    if (rc) {
        /* The legacy query uses an output pointer in its parameter block. */
        NV0080_CTRL_GPU_GET_CLASSLIST_PARAMS legacy = {
            .numClasses = NV0080_CTRL_GPU_CLASSLIST_MAX_SIZE,
            .classList = (NvP64)info->classes.classList,
        };
        rc = rm_control(rm, rm->device, NV0080_CTRL_CMD_GPU_GET_CLASSLIST,
                        &legacy, sizeof legacy);
        info->classes.numClasses = legacy.numClasses;
    }
    if (rc || info->classes.numClasses > NV0080_CTRL_GPU_CLASSLIST_MAX_SIZE)
        info->classes.numClasses = 0;
    if (details || rc)
        print_list("classes", info->classes.classList, info->classes.numClasses, rc);
    rc = rm_control(rm, rm->subdevice, NV2080_CTRL_CMD_GPU_GET_ENGINES_V2,
                    &info->engines, sizeof info->engines);
    if (rc) {
        NV2080_CTRL_GPU_GET_ENGINES_PARAMS legacy = {
            .engineCount = NV2080_GPU_MAX_ENGINES_LIST_SIZE,
            .engineList = (NvP64)info->engines.engineList,
        };
        rc = rm_control(rm, rm->subdevice, NV2080_CTRL_CMD_GPU_GET_ENGINES,
                        &legacy, sizeof legacy);
        info->engines.engineCount = legacy.engineCount;
    }
    if (rc || info->engines.engineCount > NV2080_GPU_MAX_ENGINES_LIST_SIZE)
        info->engines.engineCount = 0;
    if (details || rc)
        print_list("engines", info->engines.engineList, info->engines.engineCount, rc);
    else
        printf("  classes=%u engines=%u\n", info->classes.numClasses, info->engines.engineCount);
    for (unsigned i = 0; i < info->engines.engineCount; ++i) {
        NvU32 type = info->engines.engineList[i];
        if (!NV2080_ENGINE_TYPE_IS_NVDEC(type))
            continue;
        NV0080_CTRL_NVDEC_GET_CAPS_PARAMS_V2 caps = { .instanceId = NV2080_ENGINE_TYPE_NVDEC_IDX(type) };
        rc = rm_control(rm, rm->device, NV0080_CTRL_CMD_NVDEC_GET_CAPS_V2, &caps, sizeof caps);
        if (rc) {
            NV0080_CTRL_NVDEC_GET_CAPS_PARAMS legacy = {
                .instanceId = caps.instanceId, .capsTbl = (NvP64)caps.capsTbl,
                .capsTblSize = sizeof caps.capsTbl,
            };
            rc = rm_control(rm, rm->device, NV0080_CTRL_CMD_NVDEC_GET_CAPS,
                            &legacy, sizeof legacy);
        }
        printf("  NVDEC%u engine=%#x capBits=", caps.instanceId, type);
        if (rc)
            printf("unavailable (%s)", rm_error(rc));
        else
            for (unsigned j = 0; j < sizeof caps.capsTbl; ++j)
                printf("%02x", caps.capsTbl[j]);
        putchar('\n');
        if (!rc && caps.instanceId == 0 && details) {
            printf("  NVDEC0 codec caps: H264=%s HEVC=%s VP8=%s VP9-high=%s\n",
                   nvdec_caps_h264_disabled(caps.capsTbl) ? "no" : "yes",
                   nvdec_caps_hevc_disabled(caps.capsTbl) ? "no" : "yes",
                   nvdec_caps_vp8_supported(caps.capsTbl) ? "yes" : "no",
                   nvdec_caps_vp9_high_supported(caps.capsTbl) ? "yes" : "no");
        }
        /* The VDPAU model uses instance zero for the device-wide mask. */
        if (!rc && caps.instanceId == 0)
            report_profiles(info, caps.capsTbl, details);
    }
}
