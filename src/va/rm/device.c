#include "device.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <class/cl0000.h>
#include <class/cl0080.h>
#include <class/cl2080.h>
#include <ctrl/ctrl0000/ctrl0000gpu.h>
#include <nv-ioctl-numbers.h>

#include "channel.h"
#include "memory.h"
#include "transport.h"

int rm_query_cards(rm_inventory *out)
{
    if (!out) {
        return -EINVAL;
    }
    *out = (rm_inventory){0};

    int fd = open("/dev/nvidiactl", O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        return -errno;
    }

    nv_ioctl_rm_api_version_t version = {
        .cmd = NV_RM_API_VERSION_CMD_QUERY,
    };
    int rc = rm_ioctl_fd(fd, NV_ESC_CHECK_VERSION_STR, &version, sizeof version);
    if (rc) {
        close(fd);
        return rc;
    }
    if (!version.versionString[0]) {
        FILE *module_version = fopen("/sys/module/nvidia/version", "r");
        if (module_version) {
            if (fgets(version.versionString, sizeof version.versionString,
                      module_version)) {
                version.versionString[strcspn(version.versionString, "\r\n")] = '\0';
            }
            fclose(module_version);
        }
    }
    if (!version.versionString[0]) {
        close(fd);
        return -EINVAL;
    }
    version.versionString[sizeof version.versionString - 1] = '\0';
    char *version_end = NULL;
    out->driver.major = (uint32_t)strtoul(version.versionString, &version_end, 10);
    if (version_end && *version_end == '.') {
        out->driver.minor = (uint32_t)strtoul(version_end + 1, NULL, 10);
    }
    snprintf(out->driver.string, sizeof out->driver.string, "%s",
             version.versionString);

    nv_ioctl_card_info_t cards[NV_MAX_DEVICES] = {0};
    rc = rm_ioctl_fd(fd, NV_ESC_CARD_INFO, cards, sizeof cards);
    close(fd);
    if (rc) {
        return rc;
    }

    for (uint32_t i = 0; i < NV_MAX_DEVICES; ++i) {
        if (!cards[i].valid) {
            continue;
        }
        rm_card_info *card = &out->cards[out->count++];
        card->gpu_id = cards[i].gpu_id;
        card->minor_number = cards[i].minor_number;
        card->pci = cards[i].pci_info;
        card->raw = cards[i];
    }
    return 0;
}

static int open_gpu(const rm_card_info *card)
{
    char path[64];
    snprintf(path, sizeof path, "/dev/nvidia%u", card->minor_number);
    return open(path, O_RDWR | O_CLOEXEC);
}

int rm_open(rm_device **out, const rm_inventory *inventory,
            const rm_card_info *card)
{
    if (!out || !inventory || !card || !card->raw.valid) {
        return -EINVAL;
    }

    bool known = false;
    for (size_t i = 0; i < inventory->count && i < NV_MAX_DEVICES; ++i) {
        const rm_card_info *candidate = &inventory->cards[i];
        if (candidate->gpu_id == card->gpu_id &&
            candidate->minor_number == card->minor_number &&
            candidate->pci.domain == card->pci.domain &&
            candidate->pci.bus == card->pci.bus &&
            candidate->pci.slot == card->pci.slot &&
            candidate->pci.function == card->pci.function) {
            known = true;
            break;
        }
    }
    if (!known) {
        return -ENOENT;
    }

    const rm_abi_ops *abi = rm_abi_select(inventory->driver.major);
    if (!abi) {
        return -ENOTSUP;
    }

    rm_device *dev = calloc(1, sizeof *dev);
    if (!dev) {
        return -ENOMEM;
    }
    dev->ctl_fd = -1;
    dev->gpu_fd = -1;
    dev->card = *card;
    dev->driver = inventory->driver;
    dev->backend.abi = abi;
    pthread_mutex_init(&dev->rm_lock, NULL);

    int rc;
    dev->step = "open control";
    dev->ctl_fd = open("/dev/nvidiactl", O_RDWR | O_CLOEXEC);
    if (dev->ctl_fd < 0) {
        rc = -errno;
        goto err;
    }
    dev->step = "open GPU";
    dev->gpu_fd = open_gpu(card);
    if (dev->gpu_fd < 0) {
        rc = -errno;
        goto err;
    }
    nv_ioctl_register_fd_t reg = { .ctl_fd = dev->ctl_fd };
    dev->step = "register GPU fd";
    rc = rm_ioctl_fd(dev->gpu_fd, NV_ESC_REGISTER_FD, &reg, sizeof reg);
    if (rc) {
        goto err;
    }

    dev->step = "allocate client";
    NvHandle client = 0;
    rc = rm_alloc(dev, 0, &client, NV01_ROOT, NULL, 0);
    if (rc) {
        goto err;
    }
    dev->client = client;

    NV0000_CTRL_GPU_GET_ID_INFO_V2_PARAMS id = { .gpuId = card->gpu_id };
    dev->step = "query RM device instance";
    rc = rm_control(dev, dev->client, NV0000_CTRL_CMD_GPU_GET_ID_INFO_V2,
                    &id, sizeof id);
    if (rc) {
        goto err;
    }
    dev->device_instance = id.deviceInstance;

    NV0080_ALLOC_PARAMETERS device = { .deviceId = id.deviceInstance };
    dev->step = "allocate device";
    NvHandle device_handle = 0;
    rc = rm_alloc(dev, dev->client, &device_handle, NV01_DEVICE_0,
                  &device, sizeof device);
    if (rc) {
        goto err;
    }
    dev->device = device_handle;

    NV2080_ALLOC_PARAMETERS sub = { .subDeviceId = id.subDeviceInstance };
    dev->step = "allocate subdevice";
    NvHandle subdevice_handle = 0;
    rc = rm_alloc(dev, dev->device, &subdevice_handle, NV20_SUBDEVICE_0,
                  &sub, sizeof sub);
    if (rc) {
        goto err;
    }
    dev->subdevice = subdevice_handle;

    dev->step = "select profile";
    rc = rm_profile_query(dev, &dev->profile);
    if (rc) {
        goto err;
    }
    rc = rm_backend_select(dev->driver.major, &dev->profile, &dev->backend);
    if (rc) {
        goto err;
    }

    dev->step = "create VA space";
    rc = rm_va_space_create(dev, &dev->va_space);
    if (rc) {
        goto err;
    }
    dev->step = "create error context";
    rc = rm_error_context_create(dev, &dev->error);
    if (rc) {
        goto err;
    }

    *out = dev;
    return 0;

err:
    rm_close(dev);
    return rc;
}

void rm_close(rm_device *dev)
{
    if (!dev) {
        return;
    }
    if (dev->error) {
        rm_error_context_destroy(dev->error);
        dev->error = NULL;
    }
    if (dev->va_space) {
        rm_va_space_destroy(dev->va_space);
        dev->va_space = NULL;
    }
    if (dev->client) {
        rm_free(dev, dev->client, dev->client);
    }
    if (dev->gpu_fd >= 0) {
        close(dev->gpu_fd);
    }
    if (dev->ctl_fd >= 0) {
        close(dev->ctl_fd);
    }
    pthread_mutex_destroy(&dev->rm_lock);
    free(dev);
}

const char *rm_error_string(int rc)
{
    if (rc <= 0) {
        return rc ? strerror(-rc) : "OK";
    }
    switch ((uint32_t)rc) {
#define NV_STATUS_CODE(name, value, description) case value: return #name;
#include <nvstatuscodes.h>
#undef NV_STATUS_CODE
    default:
        return "unknown RM status";
    }
}
