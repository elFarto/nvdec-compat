#include "presentation.h"

#include <errno.h>
#include <fcntl.h>
#include <unistd.h>

#include <drm_fourcc.h>

#include "drm/dmabuf.h"

void nv_presentation_init(nv_presentation_policy *policy, const rm_device *dev,
                          const nv_layout_policy *layout,
                          nv_presentation_mode mode, const nv_drm_device_info *consumer,
                          bool split_planes)
{
    const rm_profile *profile = &dev->profile;
    *policy = (nv_presentation_policy){
        .mode = mode,
        .nv12_path = NV_PRESENT_GENERIC,
        .nv12_modifier = DRM_FORMAT_MOD_LINEAR,
    };
    if (layout) {
        policy->layout = *layout;
    }
    if (profile->kind == RM_PROFILE_KEPLER || mode != NV_PRESENTATION_SAME_GPU) {
        policy->nv12_path = NV_PRESENT_LINEAR_NV12;
    } else if (consumer && consumer->gpu_id == dev->card.gpu_id && profile->decoder &&
               !profile->reconstruction_class) {
        policy->nv12_path = NV_PRESENT_TILED_NV12;
        policy->split_planes = split_planes && profile->virtual_ranges;
        policy->nv12_modifier = DRM_FORMAT_MOD_NVIDIA_BLOCK_LINEAR_2D(
            0, consumer->sector_layout, consumer->page_kind_generation,
            consumer->generic_page_kind, 1);
    }
}

static enum nv_presentation_layout presentation_path(const nv_presentation_policy *policy,
                                                      const nv_surface *surface)
{
    if (surface->fourcc != DRM_FORMAT_NV12) {
        return NV_PRESENT_GENERIC;
    }
    /* A generic linear allocation is fine for export-only usage. Publishing
     * one for decode would pin a destination the native path cannot fill. */
    if (policy->nv12_path == NV_PRESENT_TILED_NV12 &&
        !(surface->usage & NV_SURFACE_USAGE_DECODE) &&
        !surface_allows_modifier(surface, policy->nv12_modifier)) {
        return NV_PRESENT_GENERIC;
    }
    return policy->nv12_path;
}

int nv_presentation_default(const nv_presentation_policy *policy, const nv_surface *surface,
                            nv_surface_alloc *out)
{
    enum nv_presentation_layout path = presentation_path(policy, surface);
    uint64_t modifier = path == NV_PRESENT_TILED_NV12 ? policy->nv12_modifier : DRM_FORMAT_MOD_LINEAR;
    if (!surface_allows_modifier(surface, modifier)) {
        return -ENOTSUP;
    }

    nv_layout_policy caps = policy->layout;
    uint32_t rows = surface->height;
    if (path != NV_PRESENT_GENERIC || surface->fourcc == DRM_FORMAT_NV12) {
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
    if (path == NV_PRESENT_TILED_NV12) {
        req.image_kind = NV_IMAGE_BLOCK_LINEAR;
        req.split_planes = policy->split_planes;
        req.memory_flags |= RM_MEMORY_BLOCK_LINEAR;
    } else if (path == NV_PRESENT_LINEAR_NV12) {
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

void nv_presentation_surface_usage(const nv_presentation_policy *policy,
                                   nv_surface_desc *desc)
{
    if (!policy || !desc) {
        return;
    }
    nv_surface surface = {
        .fourcc = desc->fourcc,
        .width = desc->width,
        .height = desc->height,
        .modifiers = (uint64_t *)desc->modifiers,
        .modifier_count = desc->modifier_count,
    };
    nv_surface_alloc alloc;
    if (nv_presentation_default(policy, &surface, &alloc)) {
        return;
    }
    if (alloc.kind != RM_MEMORY_KIND_LOCAL ||
        alloc.image_kind != NV_IMAGE_BLOCK_LINEAR) {
        /* Only local block-linear presentation storage can serve a decoder
         * directly. System-memory and pitch-linear placement cannot. */
        desc->usage &= ~(NV_SURFACE_USAGE_DECODE | NV_SURFACE_USAGE_REFERENCE);
    }
}

uint32_t nv_presentation_nv12_chroma(const nv_presentation_policy *policy,
                                    const nv_layout *layout)
{
    /* NVIDIA EGL needs RG88 for tiled NV12 and R470 linear output.
     * Mesa imports the same linear chroma plane as GR88. */
    if (fourcc_mod_is_vendor(layout->modifier, NVIDIA) ||
        (policy->nv12_path == NV_PRESENT_LINEAR_NV12 && policy->mode != NV_PRESENTATION_FOREIGN)) {
        return DRM_FORMAT_RG88;
    }
    return DRM_FORMAT_GR88;
}

static int export_object(nv_surface_object *obj, int drm_fd, uint32_t pitch, bool tiled)
{
    rm_memory *memory = obj->memory;
    if (memory->shared) {
        return nv_drm_export_shared(drm_fd, memory->shared, memory->size, &obj->prime_fd);
    }
    int rm_fd;
    int rc = rm_memory_export_fd(memory, &rm_fd);
    if (rc) {
        return rc;
    }
    rc = nv_drm_export_memory(drm_fd, rm_fd, memory->size, pitch, tiled,
                              memory->dev->driver.major, &obj->prime_fd);
    close(rm_fd);
    return rc;
}

int nv_presentation_export_locked(nv_surface_storage *storage, int drm_fd,
                                   nv_layout *layout, nv_export_object *objects)
{
    if (!storage || !storage->spec.exportable) {
        return -EINVAL;
    }
    bool tiled = storage->spec.image_kind == NV_IMAGE_BLOCK_LINEAR;
    uint32_t count = storage->spec.split_planes ? 2 : 1;
    for (uint32_t i = 0; i < count; ++i) {
        nv_surface_object *obj = &storage->objects[i];
        /* Re-registering the same pages would create independent reservations. */
        if (obj->prime_fd < 0) {
            int rc = export_object(obj, drm_fd, layout->planes[i].pitch, tiled);
            if (rc) {
                return rc;
            }
        }
    }
    for (uint32_t i = 0; i < count; ++i) {
        const nv_surface_object *obj = &storage->objects[i];
        int fd = fcntl(obj->prime_fd, F_DUPFD_CLOEXEC, 0);
        if (fd < 0) {
            int rc = -errno;
            while (i) {
                close(objects[--i].fd);
            }
            return rc;
        }
        objects[i] = (nv_export_object){ .fd = fd, .size = obj->memory->size };
    }
    if (storage->spec.split_planes) {
        layout->object_count = count;
        layout->planes[1].object_index = 1;
        layout->planes[1].offset = 0;
    }
    return 0;
}
