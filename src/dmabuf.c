#include "dmabuf.h"
#include "codec.h"

#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <string.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <drm_fourcc.h>
#include <xf86drm.h>
#include "nv_drm.h"
#include <nvkms-kapi-private.h>
#include <ctrl/ctrl0000/ctrl0000unix.h>
#include <class/cl0040.h>
#include <nv-ioctl-numbers.h>

struct image_format {
    const char *name;
    uint32_t fourcc;
    unsigned bytes_per_luma, planes, chroma_height;
};

static bool denied(int rc)
{
    return rc == -EACCES || rc == -EPERM;
}

static int open_node(const char *path, bool preflight)
{
    int fd = open(path, O_RDWR | O_CLOEXEC);
    int rc = fd < 0 ? -errno : fd;
    if (!preflight)
        return rc;
    if (fd >= 0) {
        printf("  DRM open %s PASS (read/write)\n", path);
        return fd;
    }

    printf("  DRM open %s (read/write) %s\n", path, strerror(-rc));
    if (denied(rc)) {
        struct stat st;
        if (!stat(path, &st)) {
            struct group *group = getgrgid(st.st_gid);
            printf("    mode=%04o group=%s gid=%ju\n", (unsigned)(st.st_mode & 0777),
                   group ? group->gr_name : "unknown", (uintmax_t)st.st_gid);
        }
        printf("    Check group membership and session ACLs with `id` and `getfacl %s`.\n", path);
        puts("    Check container or sandbox device restrictions if permissions look correct.");
    }
    return rc;
}

static int open_render_node(const nv_pci_info_t *pci, bool preflight)
{
    drmDevicePtr devices[NV_MAX_DEVICES];
    int count = drmGetDevices2(0, devices, NV_MAX_DEVICES);
    if (count < 0) {
        if (preflight)
            printf("  DRM enumeration failed (%s)\n", strerror(-count));
        return count;
    }
    int fd = -ENODEV;
    bool matched = false;
    for (int i = 0; i < count; ++i) {
        drmDevicePtr dev = devices[i];
        if (dev->bustype != DRM_BUS_PCI || !(dev->available_nodes & (1u << DRM_NODE_RENDER)))
            continue;
        drmPciBusInfoPtr bus = dev->businfo.pci;
        if (bus->domain == pci->domain && bus->bus == pci->bus &&
            bus->dev == pci->slot && bus->func == pci->function) {
            matched = true;
            fd = open_node(dev->nodes[DRM_NODE_RENDER], preflight);
            break;
        }
    }
    if (preflight && !matched)
        puts("  No matching DRM render node. Check nvidia_drm modesetting and /dev/dri visibility.");
    drmFreeDevices(devices, count);
    return fd;
}

EGLDisplay dmabuf_open_egl(int drm)
{
    PFNEGLQUERYDEVICESEXTPROC query_devices = (void *)eglGetProcAddress("eglQueryDevicesEXT");
    PFNEGLQUERYDEVICESTRINGEXTPROC query_string = (void *)eglGetProcAddress("eglQueryDeviceStringEXT");
    PFNEGLGETPLATFORMDISPLAYEXTPROC get_display = (void *)eglGetProcAddress("eglGetPlatformDisplayEXT");
    EGLDeviceEXT devices[NV_MAX_DEVICES];
    EGLint count;
    struct stat target, card = {0};
    if (!query_devices || !query_string || !get_display || fstat(drm, &target) ||
        !query_devices(NV_MAX_DEVICES, devices, &count))
        return EGL_NO_DISPLAY;
    /* R470 advertises EGL_DRM_DEVICE_FILE_EXT but not the render-node string. */
    drmDevicePtr device = NULL;
    if (!drmGetDevice2(drm, 0, &device)) {
        if ((device->available_nodes & (1u << DRM_NODE_PRIMARY)) &&
            stat(device->nodes[DRM_NODE_PRIMARY], &card))
            memset(&card, 0, sizeof card);
        drmFreeDevice(&device);
    }
    for (EGLint i = 0; i < count; ++i) {
        const char *render_node = query_string(devices[i], EGL_DRM_RENDER_NODE_FILE_EXT);
        const char *card_node = query_string(devices[i], EGL_DRM_DEVICE_FILE_EXT);
        struct stat candidate;
        bool match = render_node && !stat(render_node, &candidate) &&
                     candidate.st_rdev == target.st_rdev;
        if (!match && card.st_rdev && card_node && !stat(card_node, &candidate))
            match = candidate.st_rdev == card.st_rdev;
        if (match) {
            EGLDisplay display = get_display(EGL_PLATFORM_DEVICE_EXT, devices[i], NULL);
            if (display != EGL_NO_DISPLAY && eglInitialize(display, NULL, NULL))
                return display;
        }
    }
    return EGL_NO_DISPLAY;
}

int dmabuf_export_kms(const struct rm_device *rm, int drm, NvHandle handle,
                        size_t size, unsigned pitch, bool block_linear, int *rm_fd, int *prime_fd)
{
    *rm_fd = open("/dev/nvidiactl", O_RDWR | O_CLOEXEC);
    if (*rm_fd < 0)
        return -errno;
    NvU32 gpu_id = rm->card.gpu_id;
    int rc = rm_ioctl(*rm_fd, NV_ESC_ATTACH_GPUS_TO_FD, &gpu_id, sizeof gpu_id);
    if (rc)
        return rc;
    NV0000_CTRL_OS_UNIX_EXPORT_OBJECT_TO_FD_PARAMS export = {
        .fd = *rm_fd,
        .object = {
            .type = NV0000_CTRL_OS_UNIX_EXPORT_OBJECT_TYPE_RM,
            .data.rmObject = { .hDevice = rm->device, .hParent = rm->device, .hObject = handle },
        },
    };
    rc = rm_control(rm->ctl, rm->client, rm->client,
                    NV0000_CTRL_CMD_OS_UNIX_EXPORT_OBJECT_TO_FD, &export, sizeof export);
    if (rc)
        return rc;
    /* R470 validates the import payload at 0x20 bytes; newer drivers use the
     * exact current struct size. Zero the trailing compatibility bytes. */
    const char *h = getenv("KEP_H");
    struct {
        struct NvKmsKapiPrivImportMemoryParams params;
        uint8_t padding[0x20 - sizeof(struct NvKmsKapiPrivImportMemoryParams)];
    } layout = {
        .params = {
            .memFd = *rm_fd,
            .surfaceParams = {
                .layout = block_linear ? NvKmsSurfaceMemoryLayoutBlockLinear : NvKmsSurfaceMemoryLayoutPitch,
                .blockLinear = { .log2GobsPerBlock.y = h ? atoi(h) : 1, .pitchInBlocks = pitch / 64 },
            },
        },
    };
    struct drm_nvidia_gem_import_nvkms_memory_params gem = {
        .mem_size = size, .nvkms_params_ptr = (uintptr_t)&layout,
        .nvkms_params_size = rm->branch == 470 ? 0x20 : sizeof layout.params,
    };
    if (drmIoctl(drm, DRM_IOCTL_NVIDIA_GEM_IMPORT_NVKMS_MEMORY, &gem))
        return -errno;
    rc = drmPrimeHandleToFD(drm, gem.handle, DRM_CLOEXEC | DRM_RDWR, prime_fd);
    if (rc)
        rc = -errno;
    struct drm_gem_close release = { .handle = gem.handle };
    if (drmIoctl(drm, DRM_IOCTL_GEM_CLOSE, &release) && !rc)
        rc = -errno;
    return rc;
}

struct drm_nvidia_get_dev_info_params_470 {
    uint32_t gpu_id;
    uint32_t primary_index;
    uint32_t generic_page_kind;
    uint32_t page_kind_generation;
    uint32_t sector_layout;
};

static int get_dev_info(const struct rm_device *rm, int drm,
                        struct drm_nvidia_get_dev_info_params *info)
{
    if (rm->branch > 470)
        return drmIoctl(drm, DRM_IOCTL_NVIDIA_GET_DEV_INFO, info) ? -errno : 0;
    /* R470 lacks mig_device and supports_alloc; the ioctl payload is 20 bytes. */
    struct drm_nvidia_get_dev_info_params_470 legacy = {0};
    if (drmIoctl(drm, DRM_IOWR(DRM_COMMAND_BASE + DRM_NVIDIA_GET_DEV_INFO, legacy),
                 &legacy))
        return -errno;
    info->gpu_id = legacy.gpu_id;
    info->primary_index = legacy.primary_index;
    info->generic_page_kind = legacy.generic_page_kind;
    info->page_kind_generation = legacy.page_kind_generation;
    info->sector_layout = legacy.sector_layout;
    info->supports_alloc = 1;
    return 0;
}

static int open_device(const struct rm_device *rm, uint64_t *modifier, bool preflight)
{
    int drm = open_render_node(&rm->card.pci_info, preflight);
    if (drm < 0)
        return drm;
    struct drm_nvidia_get_dev_info_params info = {0};
    int rc = get_dev_info(rm, drm, &info);
    if (rc) {
        if (preflight)
            printf("  DRM NVIDIA_GET_DEV_INFO failed (%s)\n", strerror(-rc));
    } else if (info.gpu_id != rm->card.gpu_id) {
        if (preflight)
            puts("  DRM NVIDIA_GET_DEV_INFO returned a different GPU ID");
        rc = -EXDEV;
    } else if (!info.supports_alloc) {
        printf("  DRM GET_DEV_INFO supports_alloc=0 (check nvidia_drm modeset)\n");
        rc = -ENOTSUP;
    }
    if (rc) {
        close(drm);
        return rc;
    }
    const char *h = getenv("KEP_H");
    const char *s = getenv("KEP_S");
    *modifier = DRM_FORMAT_MOD_NVIDIA_BLOCK_LINEAR_2D(0, s ? atoi(s) : info.sector_layout,
        info.page_kind_generation, info.generic_page_kind, h ? atoi(h) : 1);
    const char *m = getenv("KEP_MOD");
    if (m)
        *modifier = !strcmp(m, "tegra") ? DRM_FORMAT_MOD_NVIDIA_TEGRA_TILED
                                         : strtoull(m, NULL, 0);
    return drm;
}

int dmabuf_open_device(const struct rm_device *rm, uint64_t *modifier)
{
    return open_device(rm, modifier, false);
}

struct test_result dmabuf_preflight(void *context)
{
    const struct drm_preflight *check = context;
    uint64_t modifier;
    int fd = open_device(check->rm, &modifier, true);
    bool peer = fd >= 0 && check->peer;
    if (peer) {
        close(fd);
        fd = open_node(check->peer, true);
    }
    if (fd >= 0) {
        close(fd);
        return (struct test_result){ .status = TEST_PASS };
    }
    /* A missing explicitly requested peer is an invalid interop target. */
    bool skip = denied(fd) || (!peer && (fd == -ENOENT || fd == -ENODEV || fd == -ENOTSUP));
    printf("  DRM preflight %s (%s)\n", skip ? "SKIP" : "FAIL", rm_error(fd));
    return (struct test_result){ .status = skip ? TEST_SKIP : TEST_FAIL };
}

int dmabuf_alloc_vram(const struct rm_device *rm, NvHandle handle, size_t size)
{
    NV_MEMORY_ALLOCATION_PARAMS params = {
        .owner = rm->client, .type = NVOS32_TYPE_IMAGE, .size = size,
        .flags = NVOS32_ALLOC_FLAGS_PERSISTENT_VIDMEM | NVOS32_ALLOC_FLAGS_MAP_NOT_REQUIRED |
                 NVOS32_ALLOC_FLAGS_IGNORE_BANK_PLACEMENT,
        .attr = DRF_DEF(OS32, _ATTR, _PHYSICALITY, _CONTIGUOUS) |
                DRF_DEF(OS32, _ATTR, _PAGE_SIZE, _BIG) | DRF_DEF(OS32, _ATTR, _FORMAT, _BLOCK_LINEAR),
    };
    return rm_alloc(rm, rm->device, &handle, NV01_MEMORY_LOCAL_USER, &params, 0);
}

static bool probe_egl(EGLDisplay display, const struct image_format *format, int fd,
                      unsigned pitch, unsigned chroma_offset, unsigned chroma_size, uint64_t modifier,
                      struct dma_stats *stats)
{
    PFNEGLQUERYDMABUFMODIFIERSEXTPROC query = (void *)eglGetProcAddress("eglQueryDmaBufModifiersEXT");
    PFNEGLCREATEIMAGEKHRPROC create = (void *)eglGetProcAddress("eglCreateImageKHR");
    PFNEGLDESTROYIMAGEKHRPROC destroy = (void *)eglGetProcAddress("eglDestroyImageKHR");
    if (display == EGL_NO_DISPLAY || !query || !create || !destroy) {
        ++stats->skipped;
        printf(" egl=SKIP");
        return true;
    }
    EGLuint64KHR mods[256];
    EGLBoolean external[256];
    EGLint count = 0;
    bool advertised = false, external_only = false;
    if (query(display, format->fourcc, 256, mods, external, &count)) {
        //for (EGLint i = 0; i < count; ++i) {
        //    printf("Got supported DMA-BUF modifier: %lx\n", mods[i]);
        //}
        for (EGLint i = 0; i < count; ++i)
            if (mods[i] == modifier) {
                advertised = true;
                external_only = external[i];
                break;
            }
    }
    static const EGLint keys[3][5] = {
        { EGL_DMA_BUF_PLANE0_FD_EXT, EGL_DMA_BUF_PLANE0_OFFSET_EXT, EGL_DMA_BUF_PLANE0_PITCH_EXT,
          EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT, EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT },
        { EGL_DMA_BUF_PLANE1_FD_EXT, EGL_DMA_BUF_PLANE1_OFFSET_EXT, EGL_DMA_BUF_PLANE1_PITCH_EXT,
          EGL_DMA_BUF_PLANE1_MODIFIER_LO_EXT, EGL_DMA_BUF_PLANE1_MODIFIER_HI_EXT },
        { EGL_DMA_BUF_PLANE2_FD_EXT, EGL_DMA_BUF_PLANE2_OFFSET_EXT, EGL_DMA_BUF_PLANE2_PITCH_EXT,
          EGL_DMA_BUF_PLANE2_MODIFIER_LO_EXT, EGL_DMA_BUF_PLANE2_MODIFIER_HI_EXT },
    };
    EGLint attrs[37] = { EGL_WIDTH, TEST_WIDTH, EGL_HEIGHT, TEST_HEIGHT,
                         EGL_LINUX_DRM_FOURCC_EXT, format->fourcc };
    unsigned n = 6;
    for (unsigned p = 0; p < format->planes; ++p) {
        EGLint values[] = { fd, p ? chroma_offset + (p - 1) * chroma_size : 0,
                            pitch, (uint32_t)modifier, modifier >> 32 };
        for (unsigned j = 0; j < 5; ++j) {
            attrs[n++] = keys[p][j];
            attrs[n++] = values[j];
        }
    }
    attrs[n] = EGL_NONE;
    EGLImageKHR image = create(display, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, NULL, attrs);
    printf(" advertised=%s%s", advertised ? "yes" : "no", external_only ? "(external)" : "");
    if (image == EGL_NO_IMAGE_KHR) {
        printf(" egl=%s(0x%x)", advertised ? "FAIL" : "reject", eglGetError());
        if (!advertised)
            ++stats->rejected;
        return !advertised;
    }
    ++stats->imported;
    bool ok = destroy(display, image) == EGL_TRUE;
    printf(" egl=PASS%s", ok ? "" : " destroy=FAIL");
    return ok;
}

struct test_result dmabuf_tests(void *context)
{
    const struct rm_device *rm = context;
    struct test_result result = {0};
    static const struct image_format formats[] = {
        { "NV12", DRM_FORMAT_NV12, 1, 2, TEST_HEIGHT / 2 },
        { "P010", DRM_FORMAT_P010, 2, 2, TEST_HEIGHT / 2 },
        { "P012", DRM_FORMAT_P012, 2, 2, TEST_HEIGHT / 2 },
        { "P016", DRM_FORMAT_P016, 2, 2, TEST_HEIGHT / 2 },
        { "NV16", DRM_FORMAT_NV16, 1, 2, TEST_HEIGHT },
        { "P210", DRM_FORMAT_P210, 2, 2, TEST_HEIGHT },
        { "YUV444", DRM_FORMAT_YUV444, 1, 3, TEST_HEIGHT },
#ifdef DRM_FORMAT_S416
        { "S416", DRM_FORMAT_S416, 2, 3, TEST_HEIGHT },
#endif
    };
    uint64_t modifier;
    int drm = dmabuf_open_device(rm, &modifier);
    if (drm < 0) {
        bool skip = drm == -ENODEV || drm == -ENOTSUP || denied(drm) || drm == -ENOENT;
        printf("  DMA-BUF %s (%s)\n", skip ? "SKIP" : "FAIL", rm_error(drm));
        result.status = skip ? TEST_SKIP : TEST_FAIL;
        return result;
    }
    EGLDisplay display = dmabuf_open_egl(drm);
    printf("  DMA-BUF synthetic VRAM block-linear modifier=0x%016" PRIx64
           " egl-device=%s\n", modifier, display == EGL_NO_DISPLAY ? "unavailable" : "available");

    result.dma.formats = sizeof formats / sizeof *formats;
    for (unsigned i = 0; i < sizeof formats / sizeof *formats; ++i) {
        const struct image_format *format = &formats[i];
        unsigned pitch = TEST_WIDTH * format->bytes_per_luma;
        unsigned chroma_offset = pitch * ((TEST_HEIGHT + 31) & ~31u);
        unsigned chroma_size = pitch * ((format->chroma_height + 31) & ~31u);
        size_t size = (chroma_offset + (format->planes - 1) * chroma_size + 0xffffu) & ~0xffffu;
        NvHandle handle = 0x90 + i;
        int export_fd = -1, prime_fd = -1;
        int rc = dmabuf_alloc_vram(rm, handle, size);
        if (!rc)
            rc = dmabuf_export_kms(rm, drm, handle, size, pitch, true, &export_fd, &prime_fd);
        printf("    %-6s", format->name);
        if (rc) {
            printf(" prime=FAIL (%s)", rm_error(rc));
            result.status = TEST_FAIL;
        } else {
            printf(" prime=PASS");
            ++result.dma.exported;
            if (!probe_egl(display, format, prime_fd, pitch, chroma_offset, chroma_size, modifier, &result.dma))
                result.status = TEST_FAIL;
        }
        putchar('\n');
        if (prime_fd >= 0)
            close(prime_fd);
        if (export_fd >= 0)
            close(export_fd);
    }
    if (display != EGL_NO_DISPLAY)
        eglTerminate(display);
    close(drm);
    if (result.status != TEST_FAIL && result.dma.skipped)
        result.status = TEST_SKIP;
    return result;
}
