#include "driver.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>

#include <va/va_drmcommon.h>

#include "drm/device.h"
#include "log.h"

static const char *profile_name(enum rm_profile_kind kind)
{
    switch (kind) {
    case RM_PROFILE_KEPLER:
        return "kepler";
    case RM_PROFILE_PASCAL:
        return "pascal";
    case RM_PROFILE_AMPERE:
        return "ampere";
    case RM_PROFILE_HOPPER:
        return "hopper";
    case RM_PROFILE_BLACKWELL:
        return "blackwell";
    case RM_PROFILE_NONE:
    default:
        return "none";
    }
}

static int find_card(const rm_inventory *inventory, uint32_t gpu_id,
                     const rm_card_info **out_card)
{
    for (size_t i = 0; i < inventory->count; ++i) {
        const rm_card_info *card = &inventory->cards[i];
        NV_LOG(NV_LOG_DEBUG,
               "card %zu: gpu_id 0x%x, pci %04x:%02x:%02x.%x, minor %u",
               i, card->gpu_id, card->pci.domain, card->pci.bus,
               card->pci.slot, card->pci.function, card->minor_number);
        if (card->gpu_id == gpu_id) {
            *out_card = card;
            return 0;
        }
    }
    return -ENOENT;
}

int nv_driver_open(VADriverContextP ctx, nv_driver **out)
{
    if (!ctx || !out) {
        return -EINVAL;
    }
    *out = NULL;
    nv_log_init();

    if (!ctx->drm_state) {
        NV_LOG(NV_LOG_ERROR, "no DRM state; a DRM fd is required");
        return -ENODEV;
    }
    struct drm_state *drm = ctx->drm_state;
    if (drm->fd < 0) {
        NV_LOG(NV_LOG_ERROR, "invalid DRM fd %d", drm->fd);
        return -EBADF;
    }

    nv_drm_device_info info = {0};
    int rc = nv_drm_device_info_query(drm->fd, &info);
    if (rc) {
        NV_LOG(NV_LOG_ERROR, "failed to query NVIDIA DRM device: %s",
               strerror(-rc));
        return rc;
    }
    NV_LOG(NV_LOG_DEBUG,
           "DRM fd %d: gpu_id 0x%x, card %u, page kind %u/%u, sector %u",
           drm->fd, info.gpu_id, info.primary_index, info.generic_page_kind,
           info.page_kind_generation, info.sector_layout);

    rm_inventory inventory = {0};
    rc = rm_query_cards(&inventory);
    if (rc) {
        NV_LOG(NV_LOG_ERROR, "failed to enumerate NVIDIA cards: %s",
               rm_error_string(rc));
        return rc;
    }
    NV_LOG(NV_LOG_INFO, "NVIDIA driver %s, %zu card(s)",
           inventory.driver.string, inventory.count);

    const rm_card_info *card = NULL;
    rc = find_card(&inventory, info.gpu_id, &card);
    if (rc) {
        NV_LOG(NV_LOG_ERROR, "gpu_id 0x%x not found in card inventory",
               info.gpu_id);
        return rc;
    }

    rm_device *rm = NULL;
    rc = rm_open(&rm, &inventory, card);
    if (rc) {
        NV_LOG(NV_LOG_ERROR, "failed to open gpu_id 0x%x: %s", info.gpu_id,
               rm_error_string(rc));
        return rc;
    }

    nv_decode_caps decode_caps = {0};
    rc = rm_decode_caps_query(rm, &decode_caps);
    if (rc) {
        NV_LOG(NV_LOG_ERROR, "no decode capabilities for PureVideo version %u: %s",
               rm->profile.video_version, rm_error_string(rc));
        rm_close(rm);
        return rc;
    }

    nv_va_profiles profiles = {0};
    rc = nv_va_profiles_resolve(&profiles, &rm->profile, &decode_caps);
    if (rc) {
        NV_LOG(NV_LOG_ERROR, "failed to resolve VA profiles: %s",
               rm_error_string(rc));
        rm_close(rm);
        return rc;
    }

    nv_driver *drv = calloc(1, sizeof *drv);
    if (!drv) {
        rm_close(rm);
        return -ENOMEM;
    }
    drv->drm_fd = drm->fd;
    drv->gpu_id = info.gpu_id;
    drv->primary_index = info.primary_index;
    drv->mig_device = info.mig_device;
    drv->generic_page_kind = info.generic_page_kind;
    drv->page_kind_generation = info.page_kind_generation;
    drv->sector_layout = info.sector_layout;
    drv->rm = rm;
    drv->decode_caps = decode_caps;
    drv->profiles = profiles;
    pthread_mutex_init(&drv->lock, NULL);

    NV_LOG(NV_LOG_INFO,
           "opened gpu_id 0x%x: profile %s, decoder 0x%x, VP%u, driver %u",
           info.gpu_id, profile_name(rm->profile.kind), rm->profile.decoder,
           decode_caps.version, rm->driver.major);
    NV_LOG(NV_LOG_DEBUG, "resolved %u VA profile(s)", profiles.count);
    *out = drv;
    return 0;
}

void nv_driver_close(nv_driver *drv)
{
    if (!drv) {
        return;
    }
    rm_close(drv->rm);
    pthread_mutex_destroy(&drv->lock);
    free(drv);
}
