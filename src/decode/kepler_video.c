#include "kepler_video.h"
#include "dmabuf_display.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

_Static_assert(TEST_SURFACE_BYTES <= (unsigned)K_SURFACE_STRIDE, "Kepler surface stride");

int kepler_video_open(struct kepler_video *k, struct channel *bsp, uint64_t *surfaces,
                      unsigned count, unsigned width, unsigned height, unsigned uv_offset)
{
    enum { H_WORK = 0x70 };
    if (!count || count > K_MAX_SURFACES)
        return -EINVAL;
    int rc = channel_open_vp(&k->vp, bsp);
    if (rc) {
        k->step = k->vp.step;
        return rc;
    }
    k->width = width;
    k->height = height;
    k->uv_offset = uv_offset;
    k->surface_count = count;
    k->step = "allocate Kepler workspace";
    rc = channel_sysmem(bsp, H_WORK, K_WORKSPACE, &k->memory);
    if (rc)
        return rc;
    k->step = "map Kepler workspace";
    rc = channel_map(bsp, H_WORK, K_WORKSPACE, DMA_4KB | DMA_COHERENT, &k->va);
    if (rc)
        return rc;
    if ((k->va & 255) || (k->va + K_WORKSPACE - 1) >> 40)
        return -EOVERFLOW;
    memset(k->memory.ptr, 0, K_WORKSPACE);
    for (unsigned i = 0; i < count; ++i) {
        k->step = "allocate Kepler surface";
        NvHandle handle = K_SURFACE_HANDLE_BASE + i;
        rc = channel_sysmem(bsp, handle, K_SURFACE_STRIDE, &k->surfaces[i]);
        if (rc)
            return rc;
        memset(k->surfaces[i].ptr, 0, K_SURFACE_STRIDE);
        k->step = "map Kepler surface";
        rc = channel_map(bsp, handle, K_SURFACE_STRIDE, DMA_4KB | DMA_COHERENT,
                         &surfaces[i]);
        if (rc)
            return rc;
        if ((surfaces[i] & 255) || (surfaces[i] + K_SURFACE_STRIDE - 1) >> 40)
            return -EOVERFLOW;
        k->surface_handle[i] = handle;
    }
    k->step = "open Kepler EGL renderer";
    if (getenv("KEP_NO_EGL"))
        return 0;
    return dmabuf_display_open(&k->display, bsp, width, height, uv_offset, 8, count,
                               K_SURFACE_STRIDE, NULL, true, false);
}

void kepler_video_close(struct kepler_video *k)
{
    dmabuf_display_close(k->display);
    for (unsigned i = 0; i < k->surface_count; ++i)
        if (k->surfaces[i].base)
            munmap(k->surfaces[i].base, k->surfaces[i].maplen);
    if (k->memory.base)
        munmap(k->memory.base, k->memory.maplen);
    channel_close(&k->vp);
}

/* One complete picture at stream offset zero, followed by two end markers. */
void kepler_stream_params(struct kepler_video *k, unsigned bytes, unsigned eos)
{
    const struct {
        uint32_t reserved, slice_bytes, reserved2, eos_bytes;
        uint32_t capacity, start, end, limit;
    } stream = {
        .slice_bytes = bytes, .eos_bytes = eos, .capacity = K_STREAM_BYTES,
        .end = bytes & ~3u, .limit = K_STREAM_BYTES,
    };
    memcpy((uint8_t *)k->memory.ptr + K_STREAM_PARAMS, &stream, sizeof stream);
}

int kepler_video_submit(struct kepler_video *k, struct channel *bsp, unsigned index,
                        const uint32_t *parse, size_t parse_count,
                        const uint32_t *reconstruct, size_t reconstruct_count)
{
    k->step = "MSVLD parse";
    int rc = channel_submit_picture(bsp, parse, parse_count, index);
    if (rc)
        return rc;
    k->step = "MSPDEC reconstruction";
    return channel_submit_picture(&k->vp, reconstruct, reconstruct_count, index);
}

/* Each plane stores even and odd lines separately in row-major 16x16
 * byte tiles. Compare directly in display order without a staging image. */
int kepler_video_compare_format(struct kepler_video *k, unsigned slot,
                                unsigned width, unsigned height, unsigned uv_offset,
                                FILE *expected, struct decode_result *result)
{
    if (slot >= k->surface_count || width != k->width || height != k->height ||
        uv_offset != k->uv_offset)
        return -EINVAL;
    const char *dump = getenv("DUMP_KEP");
    static unsigned dump_count;
    if (dump && dump_count < 4) {
        char path[256];
        snprintf(path, sizeof path, "%s.%u", dump, dump_count++);
        FILE *out = fopen(path, "wb");
        if (out) {
            fwrite(k->surfaces[slot].ptr, 1, K_SURFACE_STRIDE, out);
            long pos = ftell(expected);
            size_t frame = (size_t)width * height * 3 / 2;
            uint8_t *ref = malloc(frame);
            if (ref && fread(ref, 1, frame, expected) == frame)
                fwrite(ref, 1, frame, out);
            free(ref);
            fseek(expected, pos, SEEK_SET);
            fclose(out);
        }
    }
    if (k->display)
        return dmabuf_display_compare(k->display, slot, k->surface_handle[slot],
                                      expected, result);
    if (width > TEST_WIDTH || (width & 15))
        return -ENOTSUP;
    const uint8_t *base = k->surfaces[slot].ptr;
    uint8_t row[TEST_WIDTH];
    for (unsigned plane = 0; plane < 2; ++plane) {
        unsigned plane_height = height >> plane;
        unsigned field = (uv_offset / 2) >> plane;
        const uint8_t *src = base + (plane ? uv_offset : 0);
        for (unsigned y = 0; y < plane_height; ++y) {
            if (fread(row, 1, width, expected) != width)
                return -EIO;
            unsigned offset = (y & 1) * field + y / 32 * 16 * width + (y / 2 % 16) * 16;
            for (unsigned x = 0; x < width; ++x) {
                int d = src[offset + x / 16 * 256 + x % 16] - row[x];
                unsigned delta = d < 0 ? -d : d;
                result->different += delta != 0;
                if (delta > result->max_delta)
                    result->max_delta = delta;
            }
        }
    }
    ++result->frames;
    return 0;
}

int kepler_video_compare(struct kepler_video *k, unsigned slot, FILE *expected,
                         struct decode_result *result)
{
    return kepler_video_compare_format(k, slot, TEST_WIDTH, TEST_HEIGHT, TEST_UV_OFFSET,
                                       expected, result);
}
