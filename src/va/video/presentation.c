#include "presentation.h"

#include <errno.h>
#include <fcntl.h>
#include <unistd.h>

#include <classes/dma-copy/clc1b5.h>
#include <drm_fourcc.h>

#include "drm/dmabuf.h"

void nv_presentation_init(nv_presentation_policy *policy, const rm_device *dev,
                          nv_presentation_mode mode, const nv_drm_device_info *consumer)
{
    const rm_profile *profile = &dev->profile;
    *policy = (nv_presentation_policy){
        .mode = mode,
        .layout = profile->layout,
        .nv12_path = NV_PRESENT_EXPORT,
        .nv12_modifier = DRM_FORMAT_MOD_LINEAR,
    };
    if (profile->kind == RM_PROFILE_KEPLER ||
        (mode != NV_PRESENTATION_SAME_GPU && profile->copy_class == PASCAL_DMA_COPY_B)) {
        policy->nv12_path = NV_PRESENT_DETACHED;
    } else if (mode == NV_PRESENTATION_SAME_GPU && consumer &&
               consumer->gpu_id == dev->card.gpu_id && profile->decoder &&
               !profile->reconstruction_class) {
        policy->nv12_path = NV_PRESENT_DIRECT;
        policy->nv12_modifier = DRM_FORMAT_MOD_NVIDIA_BLOCK_LINEAR_2D(
            0, consumer->sector_layout, consumer->page_kind_generation,
            consumer->generic_page_kind, 1);
    }
}

static enum nv_presentation_use presentation_path(const nv_presentation_policy *policy,
                                                  const nv_surface *surface)
{
    if (surface->fourcc != DRM_FORMAT_NV12) {
        return NV_PRESENT_EXPORT;
    }
    /* A linear export alone does not establish a working copy path. */
    if (policy->nv12_path == NV_PRESENT_DIRECT && surface->modifier_requested &&
        surface->modifier == DRM_FORMAT_MOD_LINEAR) {
        return NV_PRESENT_EXPORT;
    }
    return policy->nv12_path;
}

int nv_presentation_default(const nv_presentation_policy *policy, const nv_surface *surface,
                            nv_surface_alloc *out)
{
    enum nv_presentation_use path = presentation_path(policy, surface);
    uint64_t modifier = path == NV_PRESENT_DIRECT ? policy->nv12_modifier : DRM_FORMAT_MOD_LINEAR;
    if (surface->modifier_requested && surface->modifier != modifier) {
        return -ENOTSUP;
    }

    nv_layout_caps caps = policy->layout;
    uint32_t rows = surface->height;
    if (path != NV_PRESENT_EXPORT) {
        /* Pad both fields independently, preserving the advertised extent. */
        caps.pitch_alignment = 64;
        caps.row_alignment = 32;
        caps.plane_alignment = 256;
        caps.allocation_alignment = 65536;
        rows = (rows + 63u) & ~63u;
    }
    nv_surface_alloc req = {
        .image_kind = NV_IMAGE_LINEAR,
        .kind = RM_MEMORY_KIND_LOCAL,
        .alignment = caps.allocation_alignment,
        .memory_flags = RM_MEMORY_IMAGE | RM_MEMORY_PERSISTENT |
                        RM_MEMORY_CONTIGUOUS | RM_MEMORY_IGNORE_BANK,
        .exportable = true,
    };
    int rc = nv_layout_select(&caps, surface->width, rows, surface->fourcc,
                              surface->usage | NV_SURFACE_USAGE_EXPORT, &req.layout);
    if (rc) {
        return rc;
    }
    req.layout.height = surface->height;
    req.layout.modifier = modifier;
    if (req.layout.allocation_size > UINT32_MAX - 0xffffu) {
        return -EOVERFLOW;
    }
    req.layout.allocation_size = (req.layout.allocation_size + 0xffffu) & ~0xffffull;
    if (path == NV_PRESENT_DIRECT) {
        req.image_kind = NV_IMAGE_BLOCK_LINEAR;
        req.memory_flags |= RM_MEMORY_BLOCK_LINEAR;
    } else if (path == NV_PRESENT_DETACHED) {
        /* R470 NVIDIA EGL imports RM system memory through NVKMS. i915
         * needs the scatterlist provided by a userspace GEM object. */
        if (policy->mode == NV_PRESENTATION_OTHER_NVIDIA) {
            req.kind = RM_MEMORY_KIND_SYSTEM;
            req.memory_flags = RM_MEMORY_NONCONTIGUOUS | RM_MEMORY_CACHED;
        } else if (policy->mode == NV_PRESENTATION_FOREIGN) {
            req.kind = RM_MEMORY_KIND_SHARED;
            req.memory_flags = 0;
        }
    }
    *out = req;
    return 0;
}

int nv_presentation_ensure_locked(const nv_presentation_policy *policy,
                                  nv_surface *surface, enum nv_presentation_use use)
{
    enum nv_presentation_use path = presentation_path(policy, surface);
    /* Detached presentation has no write-back to the reconstruction. */
    if ((use == NV_PRESENT_EXPORT_WRITE && path == NV_PRESENT_DETACHED) ||
        ((use == NV_PRESENT_DIRECT || use == NV_PRESENT_DETACHED) && use != path)) {
        return -ENOTSUP;
    }
    if (surface->presentation) {
        return 0;
    }
    nv_surface_alloc req;
    int rc = nv_presentation_default(policy, surface, &req);
    return rc ? rc : surface_ensure_presentation_locked(surface, &req);
}

uint32_t nv_presentation_nv12_chroma(const nv_presentation_policy *policy,
                                    const nv_layout *layout)
{
    /* NVIDIA EGL needs RG88 for tiled NV12 and R470 linear output.
     * Mesa imports the same linear chroma plane as GR88. */
    if (fourcc_mod_is_vendor(layout->modifier, NVIDIA) ||
        (policy->nv12_path == NV_PRESENT_DETACHED && policy->mode != NV_PRESENTATION_FOREIGN)) {
        return DRM_FORMAT_RG88;
    }
    return DRM_FORMAT_GR88;
}

static int export_storage(nv_surface_storage *storage, int drm_fd)
{
    const nv_layout *layout = &storage->spec.layout;
    rm_memory *memory = storage->region.memory;
    if (memory->shared) {
        return nv_drm_export_shared(drm_fd, memory->shared,
                                    layout->allocation_size, &storage->prime_fd);
    }
    int rm_fd;
    int rc = rm_memory_export_fd(memory, &rm_fd);
    if (rc) {
        return rc;
    }
    rc = nv_drm_export_memory(drm_fd, rm_fd, layout->allocation_size,
                              layout->planes[0].pitch,
                              storage->spec.image_kind == NV_IMAGE_BLOCK_LINEAR,
                              memory->dev->driver.major, &storage->prime_fd);
    close(rm_fd);
    return rc;
}

int nv_presentation_export_locked(nv_surface *surface, int drm_fd, int *fd)
{
    nv_surface_storage *storage = surface->presentation;
    if (!storage || !storage->spec.exportable) {
        return -EINVAL;
    }
    /* Re-registering the same pages would create independent reservations. */
    if (storage->prime_fd < 0) {
        int rc = export_storage(storage, drm_fd);
        if (rc) {
            return rc;
        }
    }
    *fd = fcntl(storage->prime_fd, F_DUPFD_CLOEXEC, 0);
    return *fd < 0 ? -errno : 0;
}
