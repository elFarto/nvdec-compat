#include "build_info.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/utsname.h>
#include <unistd.h>

#include <class/cl0000.h>
#include <class/cl0080.h>
#include <class/cl2080.h>
#include <ctrl/ctrl0000/ctrl0000gpu.h>
#include <ctrl/ctrl0080/ctrl0080gpu.h>
#include <ctrl/ctrl2080/ctrl2080fb.h>
#include <nv-ioctl-numbers.h>
#include <nv_escape.h>
#include <nv-ioctl.h>
#include <nvos.h>
#include <nvlimits.h>

static const char *rm_error(int rc)
{
    if (rc < 0)
        return strerror(-rc);
    switch ((NvU32)rc) {
#define NV_STATUS_CODE(name, value, description) case value: return #name;
#include <nvstatuscodes.h>
#undef NV_STATUS_CODE
    default:
        return "unknown RM status";
    }
}

static int rm_ioctl(int fd, unsigned nr, void *arg, size_t size)
{
    int ret;
    do {
        ret = ioctl(fd, _IOC(_IOC_READ | _IOC_WRITE, NV_IOCTL_MAGIC, nr, size), arg);
    } while (ret < 0 && errno == EINTR);
    return ret < 0 ? -errno : 0;
}

static int rm_alloc_object(int ctl, unsigned major, NvHandle client, NvHandle parent,
                           NvU32 cls, const void *params, NvU32 size, NvHandle *handle)
{
    NVOS64_PARAMETERS args = {
        .hRoot = client,
        .hObjectParent = parent,
        .hObjectNew = 0,
        .hClass = cls,
        .pAllocParms = (NvP64)params,
        .paramsSize = size,
    };
    /* Older RM versions carry the status in paramsSize or flags. */
    if (major < 535)
        args.paramsSize = 0;
    size_t envelope = major < 535 ? offsetof(NVOS64_PARAMETERS, status) : sizeof args;
    int rc = rm_ioctl(ctl, NV_ESC_RM_ALLOC, &args, envelope);
    NvU32 status = major < 525 ? args.paramsSize : major < 535 ? args.flags : args.status;
    if (rc)
        return rc;
    if (status)
        return (int)status;
    *handle = args.hObjectNew;
    return 0;
}

static int rm_control(int ctl, NvHandle client, NvHandle object, NvU32 cmd,
                      void *params, NvU32 size)
{
    NVOS54_PARAMETERS args = {
        .hClient = client,
        .hObject = object,
        .cmd = cmd,
        .params = (NvP64)params,
        .paramsSize = size,
    };
    int rc = rm_ioctl(ctl, NV_ESC_RM_CONTROL, &args, sizeof args);
    return rc ? rc : (int)args.status;
}

static int rm_free(int ctl, NvHandle client, NvHandle object)
{
    NVOS00_PARAMETERS args = {
        .hRoot = client,
        .hObjectParent = client,
        .hObjectOld = object,
    };
    int rc = rm_ioctl(ctl, NV_ESC_RM_FREE, &args, sizeof args);
    return rc ? rc : (int)args.status;
}

static void card_name(const nv_ioctl_card_info_t *card, char *name, size_t size)
{
    char path[160];
    snprintf(path, sizeof path, "/proc/driver/nvidia/gpus/%04x:%02x:%02x.%x/information",
             card->pci_info.domain, card->pci_info.bus, card->pci_info.slot,
             card->pci_info.function);
    FILE *file = fopen(path, "r");
    if (!file)
        return;
    char line[256];
    while (fgets(line, sizeof line, file)) {
        if (strncmp(line, "Model:", 6))
            continue;
        char *model = line + 6;
        while (*model == ' ' || *model == '\t')
            ++model;
        model[strcspn(model, "\r\n")] = 0;
        if (*model)
            snprintf(name, size, "%.*s", (int)size - 1, model);
        break;
    }
    fclose(file);
}

struct card_inventory {
    uint32_t instance;
    uint32_t class_count;
    NvU32 classes[NV0080_CTRL_GPU_CLASSLIST_MAX_SIZE];
    int classes_status;
    int memory_status;
    NvU32 ram_location;
    NvU32 is_zero_fb;
    NvU32 coherence;
};

static void query_memory(int ctl, NvHandle client, NvHandle subdevice,
                         struct card_inventory *info)
{
    info->memory_status = -ENOTSUP;
#if defined(NV2080_CTRL_FB_INFO_INDEX_IS_ZERO_FB) && defined(NV2080_CTRL_FB_INFO_INDEX_COHERENCE_INFO)
    NV2080_CTRL_FB_GET_INFO_V2_PARAMS params = {
        .fbInfoListSize = 3,
        .fbInfoList = {
            { .index = NV2080_CTRL_FB_INFO_INDEX_RAM_LOCATION, .data = 0 },
            { .index = NV2080_CTRL_FB_INFO_INDEX_IS_ZERO_FB, .data = 0 },
            { .index = NV2080_CTRL_FB_INFO_INDEX_COHERENCE_INFO, .data = 0 },
        },
    };
    int rc = rm_control(ctl, client, subdevice, NV2080_CTRL_CMD_FB_GET_INFO_V2,
                        &params, sizeof params);
    if (rc) {
        info->memory_status = rc;
        return;
    }
    info->ram_location = params.fbInfoList[0].data;
    info->is_zero_fb = params.fbInfoList[1].data;
    info->coherence = params.fbInfoList[2].data;
    info->memory_status = 0;
#else
    (void)ctl;
    (void)client;
    (void)subdevice;
    (void)info;
#endif
}

static int query_classes(int ctl, NvHandle client, NvHandle device,
                         struct card_inventory *info)
{
    info->classes_status = -ENOTSUP;
#ifdef NV0080_CTRL_CMD_GPU_GET_CLASSLIST_V2
    NV0080_CTRL_GPU_GET_CLASSLIST_V2_PARAMS v2 = {0};
    int v2_rc = rm_control(ctl, client, device, NV0080_CTRL_CMD_GPU_GET_CLASSLIST_V2,
                           &v2, sizeof v2);
    if (!v2_rc && v2.numClasses && v2.numClasses <= NV0080_CTRL_GPU_CLASSLIST_MAX_SIZE) {
        info->class_count = v2.numClasses;
        memcpy(info->classes, v2.classList, v2.numClasses * sizeof *v2.classList);
        info->classes_status = 0;
        return 0;
    }
    if (v2_rc)
        info->classes_status = v2_rc;
#endif
    NvU32 classes[NV0080_CTRL_GPU_CLASSLIST_MAX_SIZE] = {0};
    NV0080_CTRL_GPU_GET_CLASSLIST_PARAMS legacy = {
        .numClasses = NV0080_CTRL_GPU_CLASSLIST_MAX_SIZE,
        .classList = (NvP64)classes,
    };
    int legacy_rc = rm_control(ctl, client, device, NV0080_CTRL_CMD_GPU_GET_CLASSLIST,
                               &legacy, sizeof legacy);
    if (legacy_rc || !legacy.numClasses || legacy.numClasses > NV0080_CTRL_GPU_CLASSLIST_MAX_SIZE) {
        return legacy_rc ? legacy_rc : -ENOTSUP;
    }
    info->class_count = legacy.numClasses;
    memcpy(info->classes, classes, legacy.numClasses * sizeof *classes);
    info->classes_status = 0;
    return 0;
}

/* Query the RM instance reported by GPU_GET_ID_INFO_V2 and the supported
 * class list using a temporary client. This intentionally does not require a
 * known profile or driver ABI beyond the allocation envelope used by the
 * loader. */
static int card_probe(const nv_ioctl_card_info_t *card, uint32_t major,
                      struct card_inventory *info)
{
    *info = (struct card_inventory){ .memory_status = -ENOTSUP };
    char path[64];
    snprintf(path, sizeof path, "/dev/nvidia%u", card->minor_number);
    int gpu = open(path, O_RDWR | O_CLOEXEC);
    if (gpu < 0)
        return -errno;
    int ctl = open("/dev/nvidiactl", O_RDWR | O_CLOEXEC);
    if (ctl < 0) {
        int rc = -errno;
        close(gpu);
        return rc;
    }
    nv_ioctl_register_fd_t reg = { .ctl_fd = ctl };
    int rc = rm_ioctl(gpu, NV_ESC_REGISTER_FD, &reg, sizeof reg);
    NvHandle client = 0;
    if (!rc)
        rc = rm_alloc_object(ctl, major, 0, 0, NV01_ROOT, NULL, 0, &client);
    if (!rc) {
        NV0000_CTRL_GPU_GET_ID_INFO_V2_PARAMS id = { .gpuId = card->gpu_id };
        rc = rm_control(ctl, client, client, NV0000_CTRL_CMD_GPU_GET_ID_INFO_V2,
                        &id, sizeof id);
        if (!rc) {
            info->instance = id.deviceInstance;
            NV0080_ALLOC_PARAMETERS device = { .deviceId = id.deviceInstance };
            NvHandle device_handle = 0;
            int class_rc = rm_alloc_object(ctl, major, client, client, NV01_DEVICE_0,
                                           &device, sizeof device, &device_handle);
            if (!class_rc) {
                class_rc = query_classes(ctl, client, device_handle, info);
                NV2080_ALLOC_PARAMETERS subdevice = { .subDeviceId = id.subDeviceInstance };
                NvHandle subdevice_handle = 0;
                int sub_rc = rm_alloc_object(ctl, major, client, device_handle,
                                             NV20_SUBDEVICE_0, &subdevice,
                                             sizeof subdevice, &subdevice_handle);
                if (!sub_rc)
                    query_memory(ctl, client, subdevice_handle, info);
                else
                    info->memory_status = sub_rc;
            } else if (class_rc > 0)
                class_rc = -class_rc;
            info->classes_status = class_rc;
        }
        int free_rc = rm_free(ctl, client, client);
        if (!rc)
            rc = free_rc;
    }
    close(ctl);
    close(gpu);
    return rc;
}

static void print_classes(const struct card_inventory *info)
{
    if (info->classes_status) {
        printf("  classes unavailable (%s)\n", rm_error(info->classes_status));
        return;
    }
    printf("  classes[%u]", info->class_count);
    for (uint32_t i = 0; i < info->class_count; ++i) {
        if (i && i % 20 == 0)
            printf("\n    ");
        printf(" %04x", info->classes[i]);
    }
    putchar('\n');
}

static void print_memory(const struct card_inventory *info)
{
    if (info->memory_status) {
        printf("  memory unavailable (%s)\n", rm_error(info->memory_status));
        return;
    }
#if defined(NV2080_CTRL_FB_INFO_INDEX_IS_ZERO_FB) && defined(NV2080_CTRL_FB_INFO_INDEX_COHERENCE_INFO)
    bool unified = info->is_zero_fb == 1 ||
                   info->ram_location == NV2080_CTRL_FB_INFO_RAM_LOCATION_SYS_SHARED;
    bool coherent = unified &&
                    info->coherence == NV2080_CTRL_FB_INFO_INDEX_COHERENCE_INFO_FULLY_COHERENT;
    printf("  memory: unified=%s fully_coherent=%s (IS_ZERO_FB=%u RAM_LOCATION=%#x COHERENCE=%#x)\n",
           unified ? "yes" : "no", coherent ? "yes" : "no",
           info->is_zero_fb, info->ram_location, info->coherence);
#else
    printf("  memory unavailable (%s)\n", rm_error(-ENOTSUP));
#endif
}

static void usage(const char *app)
{
    fprintf(stderr, "Usage: %s [--minor N]\n", app);
}

int main(int argc, char **argv)
{
    long minor = -1;
    for (int i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "--help")) {
            usage(argv[0]);
            return 0;
        } else if (!strcmp(argv[i], "--minor") && i + 1 < argc) {
            char *end;
            errno = 0;
            minor = strtol(argv[++i], &end, 0);
            if (errno || end == argv[i] || *end || minor < 0 || minor > UINT32_MAX) {
                usage(argv[0]);
                return 2;
            }
        } else {
            usage(argv[0]);
            return 2;
        }
    }

    setvbuf(stdout, NULL, _IOLBF, 0);
    struct utsname system;
    printf("nvdec-tracer");
    if (!uname(&system))
        printf(" | %s %s %s", system.sysname, system.release, system.machine);
    putchar('\n');
    printf("Build  project=%s open-gpu-doc=%s open-gpu-kernel-modules=%s\n",
           PROJECT_REVISION, GPU_DOC_REVISION, GPU_KERNEL_REVISION);

    int ctl = open("/dev/nvidiactl", O_RDWR | O_CLOEXEC);
    if (ctl < 0) {
        printf("RM probe FAIL (%s)\n", strerror(errno));
        return 1;
    }
    nv_ioctl_rm_api_version_t version = { .cmd = NV_RM_API_VERSION_CMD_QUERY };
    int rc = rm_ioctl(ctl, NV_ESC_CHECK_VERSION_STR, &version, sizeof version);
    if (rc) {
        printf("RM probe FAIL (%s)\n", rm_error(rc));
        close(ctl);
        return 1;
    }
    version.versionString[sizeof version.versionString - 1] = 0;
    if (!version.versionString[0]) {
        FILE *module_version = fopen("/sys/module/nvidia/version", "r");
        if (module_version) {
            if (fgets(version.versionString, sizeof version.versionString, module_version))
                version.versionString[strcspn(version.versionString, "\r\n")] = 0;
            fclose(module_version);
        }
    }
    unsigned major = (unsigned)strtoul(version.versionString, NULL, 10);
    nv_ioctl_card_info_t cards[NV_MAX_DEVICES] = {0};
    rc = rm_ioctl(ctl, NV_ESC_CARD_INFO, cards, sizeof cards);
    close(ctl);
    if (rc) {
        printf("RM probe FAIL (%s)\n", rm_error(rc));
        return 1;
    }
    printf("driver=%s RM-version-reply=%u\n",
           major ? version.versionString : "unknown", version.reply);

    unsigned found = 0, failures = 0;
    for (unsigned i = 0; i < NV_MAX_DEVICES; ++i) {
        const nv_ioctl_card_info_t *card = &cards[i];
        if (!card->valid || (minor >= 0 && card->minor_number != (unsigned long)minor))
            continue;
        ++found;
        const nv_pci_info_t *pci = &card->pci_info;
        struct card_inventory info = {0};
        rc = major >= 470 ? card_probe(card, major, &info) : -ENOTSUP;
        if (rc) {
            printf("GPU %u %04x:%02x:%02x.%u [%04x:%04x] id=%08x inventory %s (%s)\n",
                   card->minor_number, pci->domain, pci->bus, pci->slot, pci->function,
                   pci->vendor_id, pci->device_id, card->gpu_id,
                   rc == -ENOTSUP ? "SKIP" : "FAIL", rm_error(rc));
            if (rc != -ENOTSUP)
                ++failures;
            continue;
        }
        char name[128] = "name unavailable";
        card_name(card, name, sizeof name);
        printf("GPU %u %04x:%02x:%02x.%u [%04x:%04x] id=%08x rm-instance=%u %s\n",
               card->minor_number, pci->domain, pci->bus, pci->slot, pci->function,
               pci->vendor_id, pci->device_id, card->gpu_id, info.instance, name);
        print_classes(&info);
        print_memory(&info);
    }
    if (!found) {
        printf("No matching NVIDIA GPU\n");
        return 1;
    }
    return failures != 0;
}
