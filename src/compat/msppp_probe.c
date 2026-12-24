/*
 * MSPPP hardware probe for GK104 on R470 (scratch tool, not shipped).
 *
 * Goal: prove the MSPPP engine (class 0x90b3) can consume a tile16x16
 * NV12 surface (the MSPDEC output format) and write a block-linear
 * surface, and discover the exact output layout.
 *
 * The method sequence mirrors nouveau nvc0_video_ppp.c:
 *   0x700 = (stride_out<<24)|(stride_out<<16)|codec
 *   0x704 = (stride_in<<24)|(stride_in<<16)|(dec_h<<8)|dec_w
 *   0x708..0x714 = four input addresses (256-byte units)
 *   0x718..0x724 = four output addresses (two resources x base/field1)
 *   0x734 = comm_seq, ppp_caps
 *   0x300 = execute
 * Strides are in macroblock (256-byte-per-MB-row) units.
 *
 * Build (from build/):
 *   gcc -std=gnu11 -D_GNU_SOURCE -I../src -I../open-gpu-doc \
 *       -I../open-gpu-kernel-modules/src/common/sdk/nvidia/inc \
 *       -I../open-gpu-kernel-modules/src/common/inc \
 *       -I../open-gpu-kernel-modules/kernel-open/common/inc \
 *       msppp_probe.c ../src/rm.c ../src/report.c -o msppp_probe
 */
#include "rm.h"
#include "report.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <class/cl0000.h>
#include <class/cl0002.h>
#include <class/cl0040.h>
#include <class/cl0070.h>
#include <class/cl2080.h>
#include <class/clc06f.h>
#include <class/clca6f.h>
#include <classes/video/clc9b0.h>
#include <ctrl/ctrl906f.h>
#include <ctrl/ctrla06f/ctrla06fgpfifo.h>

#include "rm_channel_580.h"

#define GF100_MSPPP               0x90b3u
#define KEPLER_CHANNEL_GPFIFO_A   0xa06fu
#define ENGINE_PPP                0x20u /* NV2080_ENGINE_TYPE_PPP */

enum { H_VA = 2, H_ERRMEM = 0x3f, H_ERRCTX, H_PBMEM, H_CHAN, H_FENCEMEM, H_ENGINE = 0x63 };
enum { ERROR_NOTIFIER_BYTES = 0xb0, PUSHBUFFER_BYTES = 0x10000, USERD_BYTES = 0x200,
       FENCE_BYTES = 0x1000, PB_RING_OFF = 0x1000, PB_CMD_OFF = 0x2000,
       RING_ENTRIES = 64, PB_SLOT_BYTES = 0x200 };

static unsigned g_subch = 4;
#define SUBCH g_subch

#define PB_INC(subch, method, count) \
    ((1u << 29) | ((uint32_t)(count) << 16) | ((uint32_t)(subch) << 13) | \
     ((uint32_t)(method) >> 2))

#define SYS_NONCONTIGUOUS_CACHED() \
    (DRF_DEF(OS02, _FLAGS, _PHYSICALITY, _NONCONTIGUOUS) | \
     DRF_DEF(OS02, _FLAGS, _COHERENCY, _CACHED))
#define DMA_4KB_VALUE DRF_DEF(OS46, _FLAGS, _PAGE_SIZE, _4KB)
#define DMA_COHERENT_VALUE DRF_DEF(OS46, _FLAGS, _CACHE_SNOOP, _ENABLE)



struct probe {
    struct rm_device rm;
    uint64_t pb_va, fence_va;
    rm_mapping pb, fence, errnote, userd;
    uint32_t put;
};

static int fail(const char *what, int rc)
{
    fprintf(stderr, "FAIL %s: %s (0x%x)\n", what, rm_error(rc), rc);
    return rc;
}

static void dump_notifier(const struct probe *p, const char *label)
{
    const volatile uint32_t *err = p->errnote.ptr;
    bool clean = true;
    for (unsigned i = 0; i < 16; ++i)
        clean &= !err[i];
    if (clean) {
        printf("notifier[%s]: clean\n", label);
        return;
    }
    printf("notifier[%s]:", label);
    for (unsigned i = 0; i < 16; ++i)
        printf(" %08x", err[i]);
    putchar('\n');
}

static int wait_value(const volatile uint32_t *ptr, uint32_t expected, unsigned seconds)
{
    const struct timespec interval = { .tv_nsec = 1000000 };
    for (unsigned i = 0; i < seconds * 1000; ++i) {
        if (*ptr == expected)
            return 0;
        nanosleep(&interval, NULL);
    }
    return -ETIMEDOUT;
}

static int probe_submit(struct probe *p, const uint32_t *words, size_t count)
{
    if (!count || count > PB_SLOT_BYTES / sizeof(*words))
        return -EINVAL;
    size_t offset = PB_CMD_OFF + p->put * PB_SLOT_BYTES;
    uint64_t va = p->pb_va + offset;
    if (va >> 40)
        return -EOVERFLOW;
    memcpy((char *)p->pb.ptr + offset, words, count * sizeof(*words));
    uint32_t *ring = (uint32_t *)((char *)p->pb.ptr + PB_RING_OFF);
    ring[p->put * 2] = (uint32_t)va & ~3u;
    ring[p->put * 2 + 1] = (uint32_t)(va >> 32) | ((uint32_t)count << 10);
    __asm__ volatile("sfence" ::: "memory");
    ((volatile Nvca6fControl *)p->userd.ptr)->GPPut = (p->put + 1) % RING_ENTRIES;
    __asm__ volatile("sfence" ::: "memory");
    p->put = (p->put + 1) % RING_ENTRIES;
    return 0;
}

struct geometry {
    unsigned width, height;
    uint32_t mb_w, mb_h, y2, cbcr, cbcr2; /* 256-byte units */
    size_t in_bytes, y_bytes, cbcr_bytes;
};

static void geom_init(struct geometry *g, unsigned width, unsigned height)
{
    g->width = width;
    g->height = height;
    g->mb_w = (width + 15) / 16;
    g->mb_h = (height + 15) / 16;
    g->y2 = ((height + 31) / 32) * g->mb_w;      /* nouveau_vp3: mb_half(h)*mb(w) */
    g->cbcr = 2 * g->y2;
    g->cbcr2 = g->cbcr + g->mb_w * (((height + 63) & ~63u) >> 6);
    g->in_bytes = (size_t)(2 * (g->cbcr2 - g->cbcr) + g->cbcr) << 8;
    g->y_bytes = (size_t)g->y2 << 8;             /* one Y field */
    g->cbcr_bytes = (size_t)(g->cbcr2 - g->cbcr) << 8;
}

/* Fill the tile16x16 input. Even Y tiles carry their flat index (mod 256)+1
 * so individual tiles stay identifiable in the output; other planes get
 * distinct constants. With `uniq`, the odd Y field also gets per-tile
 * unique values (offset by 128) so its output layout can be resolved. */
static void fill_input(uint8_t *buf, const struct geometry *g, bool uniq)
{
    size_t y_field = g->y2 << 8;          /* bytes per Y field */
    size_t c_field = (size_t)(g->cbcr2 - g->cbcr) << 8;
    uint32_t mb_w = g->mb_w, mb_rows = (g->height + 31) / 32;
    memset(buf, 0xcc, g->in_bytes);
    //1 number per tile
    // for (unsigned field = 0; field < 2; ++field) {
    //     uint8_t *y = buf + field * y_field;
    //     unsigned n = 0;
    //     for (unsigned row = 0; row < mb_rows; ++row)
    //         for (unsigned col = 0; col < mb_w; ++col, ++n) {
    //             uint8_t value = field ? (uniq ? (uint8_t)(((n + 128) % 255) + 1)
    //                                           : 0xf0)
    //                                   : (uint8_t)((n % 255) + 1);
    //             memset(y + (row * mb_w + col) * 256, value, 256);
    //         }
    // }
    //unique value for each tile's pixel
    for (unsigned field = 0; field < 2; ++field) {
        uint8_t *y = buf + field * y_field;
        unsigned n = 0;
        //printf("filling input: field: %d, mb_rows: %d, mb_w: %d\n", field, mb_rows, mb_w);
        for (unsigned row = 0; row < mb_rows; ++row)
            for (unsigned col = 0; col < mb_w; ++col, ++n) {
                uint8_t *tmp = y + (row * mb_w + col) * 256;
                for (unsigned cell = 0; cell < 256; cell++) {
                    tmp[cell] = field == 0 ? cell : 255 - cell;
                }
            }
    }
    uint8_t *uv_even = buf + g->cbcr * 256;
    uint8_t *uv_odd = uv_even + c_field;
    if (uniq) {
        /* Same per-tile scheme as the Y fields, so every chroma tile is
         * uniquely identifiable in the output (c tiles = c_field / 256). */
        unsigned n = 0;
        for (unsigned row = 0; row < c_field / 256 / mb_w; ++row)
            for (unsigned col = 0; col < mb_w; ++col, ++n)
                memset(uv_even + n * 256, (uint8_t)((n % 255) + 1), 256);
        n = 0;
        for (unsigned row = 0; row < c_field / 256 / mb_w; ++row)
            for (unsigned col = 0; col < mb_w; ++col, ++n)
                memset(uv_odd + n * 256,
                       (uint8_t)(((n + 128) % 255) + 1), 256);
    } else {
        memset(uv_even, 0xe0, c_field);
        memset(uv_odd, 0xd0, c_field);
    }
}

struct options {
    bool sysmem_in;
    uint32_t execute;
    bool semaphore;
    bool watchdog;
    uint32_t codec;      /* low 12 bits of method 0x700 */
    uint32_t caps;       /* ppp_caps at 0x734 */
    const char *dump;
    unsigned width, height;
    unsigned out_format; /* OS32 _FORMAT: 0=pitch, 1=swizzled, 2=block-linear */
    bool sysmem_out;     /* allocate destinations in system memory */
    unsigned stride_out; /* overrides the 0x700 stride_out field; 0 = mb_w */
    unsigned decw;       /* overrides the 0x704 dec_w byte; 0 = mb_w */
    unsigned low700;     /* overrides the 0x700 low 12 bits (codec); 0 = codec */
    bool uniq;           /* give odd-field Y tiles unique values too;
                            chroma tiles get the same per-tile scheme */
    const char *nv12out; /* write one NV12-ordered file: Y (both fields)
                            followed by CbCr (both fields) */
    unsigned minor;
    bool minor_set;
    unsigned app;
    struct { uint32_t method, value; } init_extra[16];
    unsigned init_extra_count;
    struct { uint32_t method, value; } extra[16];
    unsigned extra_count;
};

static int run(struct probe *p, const struct options *opt)
{
    struct geometry g;
    geom_init(&g, opt->width, opt->height);
    printf("geometry %ux%u: mb %ux%u, y2=0x%x cbcr=0x%x cbcr2=0x%x (units), input=0x%zx y_field=0x%zx cbcr_field=0x%zx\n",
           g.width, g.height, g.mb_w, g.mb_h, g.y2, g.cbcr, g.cbcr2, g.in_bytes, g.y_bytes, g.cbcr_bytes);

    /* ---- input surface ---- */
    NvHandle hIn = 0x100, hY = 0x110, hC = 0x120;
    uint64_t in_va = 0, y_va = 0, c_va = 0;
    rm_mapping in_map = {0}, y_map = {0}, c_map = {0};
    int rc;
    if (opt->sysmem_in) {
        rc = rm_sysmem_alloc(&p->rm, hIn, g.in_bytes, SYS_NONCONTIGUOUS_CACHED(), &in_map);
        if (rc)
            return fail("sysmem input alloc", rc);
        rc = rm_map_memory_dma(&p->rm, p->rm.device, H_VA, hIn, 0, g.in_bytes,
                               DMA_4KB_VALUE | DMA_COHERENT_VALUE, &in_va);
        if (rc)
            return fail("sysmem input map", rc);
    } else {
        NV_MEMORY_ALLOCATION_PARAMS params = {
            .owner = 0x70757368u,
            .type = NVOS32_TYPE_IMAGE,
            .flags = NVOS32_ALLOC_FLAGS_ALIGNMENT_FORCE | NVOS32_ALLOC_FLAGS_MEMORY_HANDLE_PROVIDED | NVOS32_ALLOC_FLAGS_MAP_NOT_REQUIRED,
            .attr = DRF_DEF(OS32, _ATTR, _PAGE_SIZE, _4KB),
            .size = g.in_bytes,
            .alignment = 0x100,
        };
        rc = rm_alloc(&p->rm, p->rm.device, &hIn, NV01_MEMORY_LOCAL_USER, &params, 0);
        if (rc)
            return fail("vram input alloc", rc);
        rc = rm_map_cpu(&p->rm, p->rm.subdevice, hIn, g.in_bytes, &in_map);
        if (rc)
            return fail("vram input cpu map", rc);
        rc = rm_map_memory_dma(&p->rm, p->rm.device, H_VA, hIn, 0, g.in_bytes,
                               DMA_4KB_VALUE | DMA_COHERENT_VALUE, &in_va);
        if (rc)
            return fail("vram input dma map", rc);
    }
    fill_input(in_map.ptr, &g, opt->uniq);
    printf("input va=0x%lx (%s)\n", (unsigned long)in_va, opt->sysmem_in ? "sysmem" : "vram");

    /* ---- output surfaces ---- */
    uint32_t fmt = opt->out_format == 1 ? DRF_DEF(OS32, _ATTR, _FORMAT, _SWIZZLED) :
                   opt->out_format == 2 ? DRF_DEF(OS32, _ATTR, _FORMAT, _BLOCK_LINEAR) :
                   DRF_DEF(OS32, _ATTR, _FORMAT, _PITCH);
    for (int i = 0; i < 2; ++i) {
        NvHandle *handle = i ? &hC : &hY;
        size_t size = (i ? g.cbcr_bytes : g.y_bytes) * 2;
        uint64_t *va = i ? &c_va : &y_va;
        rm_mapping *map = i ? &c_map : &y_map;
        if (opt->sysmem_out) {
            rc = rm_sysmem_alloc(&p->rm, *handle, size, SYS_NONCONTIGUOUS_CACHED(), map);
            if (rc)
                return fail(i ? "sysmem cbcr alloc" : "sysmem y alloc", rc);
        } else {
            NV_MEMORY_ALLOCATION_PARAMS params = {
                .owner = 0xf00,
                .type = NVOS32_TYPE_IMAGE,
                .flags = NVOS32_ALLOC_FLAGS_ALIGNMENT_FORCE | NVOS32_ALLOC_FLAGS_MEMORY_HANDLE_PROVIDED | NVOS32_ALLOC_FLAGS_MAP_NOT_REQUIRED,
                .attr = DRF_DEF(OS32, _ATTR, _PAGE_SIZE, _4KB) | fmt |
                        DRF_DEF(OS32, _ATTR, _COHERENCY, _WRITE_COMBINE),
                .size = size,
                .alignment = 0x100,
            };
            rc = rm_alloc(&p->rm, p->rm.device, handle, NV01_MEMORY_LOCAL_USER, &params, 0);
            if (rc)
                return fail(i ? "cbcr alloc" : "y alloc", rc);
            rc = rm_map_cpu(&p->rm, p->rm.subdevice, *handle, size, map);
            if (rc)
                return fail("output cpu map", rc);
        }
        rc = rm_map_memory_dma(&p->rm, p->rm.device, H_VA, *handle, 0, size,DMA_4KB_VALUE | DMA_COHERENT_VALUE, va);
        if (rc)
            return fail("output dma map", rc);
        memset(map->ptr, 0xcc, size);
    }
    printf("Y  va=0x%lx size=0x%zx fmt=%u %s\nC  va=0x%lx size=0x%zx fmt=%u %s\n",
           (unsigned long)y_va, g.y_bytes * 2, opt->out_format,
           opt->sysmem_out ? "sysmem" : "vram",
           (unsigned long)c_va, g.cbcr_bytes * 2, opt->out_format,
           opt->sysmem_out ? "sysmem" : "vram");

    /* ---- the MSPPP submission ---- */
    uint32_t seq = 1;
    uint64_t sem_va = p->fence_va + 0x100;
    size_t n = 0;
    unsigned stride_out = opt->stride_out ? opt->stride_out : g.mb_w;
    unsigned dec_w = opt->decw ? opt->decw : g.mb_w;
    unsigned low700 = opt->low700 ? opt->low700 : opt->codec;
    uint32_t pb[64];
    pb[n++] = PB_INC(SUBCH, 0x700, 1);
    pb[n++] = (stride_out << 24) | (stride_out << 16) | low700;
    pb[n++] = PB_INC(SUBCH, 0x704, 1);
    pb[n++] = (g.mb_w << 24) | (g.mb_w << 16) | (((g.height + 15) / 16) << 8) | dec_w;
    pb[n++] = PB_INC(SUBCH, 0x708, 4);
    pb[n++] = (uint32_t)(in_va >> 8);
    pb[n++] = (uint32_t)((in_va + ((uint64_t)g.y2 << 8)) >> 8);
    pb[n++] = (uint32_t)((in_va + ((uint64_t)g.cbcr << 8)) >> 8);
    pb[n++] = (uint32_t)((in_va + ((uint64_t)g.cbcr2 << 8)) >> 8);
    pb[n++] = PB_INC(SUBCH, 0x718, 4);
    pb[n++] = (uint32_t)(y_va >> 8);
    pb[n++] = (uint32_t)((y_va + g.y_bytes) >> 8);
    pb[n++] = (uint32_t)(c_va >> 8);
    pb[n++] = (uint32_t)((c_va + g.cbcr_bytes) >> 8);
    pb[n++] = PB_INC(SUBCH, 0x734, 2);
    pb[n++] = seq;
    pb[n++] = opt->caps;
    if (opt->semaphore) {
        pb[n++] = PB_INC(SUBCH, NVC9B0_SEMAPHORE_A, 3);
        pb[n++] = (uint32_t)(sem_va >> 32);
        pb[n++] = (uint32_t)sem_va;
        pb[n++] = seq;
    }
    for (unsigned i = 0; i < opt->extra_count; ++i) {
        pb[n++] = PB_INC(SUBCH, opt->extra[i].method, 1);
        pb[n++] = opt->extra[i].value;
    }
    pb[n++] = PB_INC(SUBCH, NVC9B0_EXECUTE, 1);
    pb[n++] = opt->execute;

    printf("submitting %zu words: codec=0x%x caps=0x%x execute=%u sem=%d\n",
           n, opt->codec & 0xfff, opt->caps, opt->execute, opt->semaphore);
    rc = probe_submit(p, pb, n);
    if (rc)
        return fail("submit", rc);

    if (opt->semaphore) {
        rc = wait_value((const volatile uint32_t *)((char *)p->fence.ptr + 0x100), seq, 1);
        if (rc) {
            printf("TIMEOUT waiting for semaphore\n");
            dump_notifier(p, "msppp-timeout");
            uint32_t health[] = {
                PB_INC(0, NVC06F_SEMAPHOREA, 4), (uint32_t)(p->fence_va >> 32), (uint32_t)p->fence_va, 2,
                DRF_DEF(C06F, _SEMAPHORED, _OPERATION, _RELEASE) |
                DRF_DEF(C06F, _SEMAPHORED, _RELEASE_SIZE, _4BYTE) |
                DRF_DEF(C06F, _SEMAPHORED, _RELEASE_WFI, _DIS),
            };
            probe_submit(p, health, sizeof health / sizeof *health);
            int hrc = wait_value((const volatile uint32_t *)p->fence.ptr, 2, 1);
            printf("channel health after timeout: %s\n", hrc ? "DEAD-or-STUCK" : "alive");
        } else {
            printf("semaphore released after execute=%u\n", opt->execute);
        }
    } else {
        usleep(200000);
    }

    if (opt->nv12out) {
        /* One NV12-ordered buffer: luma resource (even field then odd
         * field) followed by the CbCr resource (even then odd field),
         * each plane exactly as the engine wrote it. */
        FILE *f = fopen(opt->nv12out, "wb");
        if (!f)
            return fail("nv12out open", errno);
        fwrite(y_map.ptr, 1, g.y_bytes * 2, f);
        fwrite(c_map.ptr, 1, g.cbcr_bytes * 2, f);
        fclose(f);
        printf("wrote %s: Y %zu bytes (even+odd field) + CbCr %zu bytes (even+odd field)\n", opt->nv12out, g.y_bytes * 2, g.cbcr_bytes * 2);
    }

    if (opt->dump) {
        char path[256];

        snprintf(path, sizeof path, "%s.in.y", opt->dump);
        FILE *f = fopen(path, "wb");
        if (f) { fwrite(in_map.ptr, 1, (g.y2 << 8) * 2, f); fclose(f); }

        snprintf(path, sizeof path, "%s.y", opt->dump);
        f = fopen(path, "wb");
        if (f) { fwrite(y_map.ptr, 1, g.y_bytes * 2, f); fclose(f); }
        snprintf(path, sizeof path, "%s.cbcr", opt->dump);
        f = fopen(path, "wb");
        if (f) { fwrite(c_map.ptr, 1, g.cbcr_bytes * 2, f); fclose(f); }
        printf("dumped outputs to %s.y / %s.cbcr\n", opt->dump, opt->dump);
    }

    /* quick output statistics */
    //for (int i = 0; i < 2; ++i) {
    //    const uint8_t *buf = i ? c_map.ptr : y_map.ptr;
    //    size_t size = (i ? g.cbcr_bytes : g.y_bytes) * 2;
    //    size_t changed = 0, nonzero = 0;
    //    uint32_t hist[8] = {0};
    //    for (size_t j = 0; j < size; ++j) {
    //        if (buf[j] != 0xcc)
    //            ++changed;
    //        if (buf[j])
    //            ++nonzero;
    //        if (buf[j] < 8)
    //            ++hist[buf[j]];
    //    }
    //    printf("%s: %zu/%zu bytes changed from 0xcc, %zu nonzero; "
    //           "hist[0..7] = %u %u %u %u %u %u %u %u; first16:",
    //           i ? "CbCr" : "Y", changed, size, nonzero,
    //           hist[0], hist[1], hist[2], hist[3], hist[4], hist[5], hist[6], hist[7]);
    //    for (size_t j = 0; j < 16; ++j)
    //        printf(" %02x", buf[j]);
    //    putchar('\n');
    //}
    return 0;
}

int main(int argc, char **argv)
{
    struct options opt = {
        .execute = 1, .semaphore = true, .watchdog = true, .codec = 0x1413, .caps = 0x10,
        .width = 640, .height = 360, .out_format = 2, .app = 3,
    };
    for (int i = 1; i < argc; ++i) {
        const char *a = argv[i];
        if (!strcmp(a, "--sysmem-in"))
            opt.sysmem_in = true;
        else if (!strcmp(a, "--vram-in"))
            opt.sysmem_in = false;
        else if (!strcmp(a, "--execute") && i + 1 < argc)
            opt.execute = strtoul(argv[++i], NULL, 0);
        else if (!strcmp(a, "--nosemaphore"))
            opt.semaphore = false;
        else if (!strcmp(a, "--nowatchdog"))
            opt.watchdog = false;
        else if (!strcmp(a, "--subch") && i + 1 < argc)
            g_subch = strtoul(argv[++i], NULL, 0);
        else if (!strcmp(a, "--codec") && i + 1 < argc) {
            const char *v = argv[++i];
            opt.codec = !strcmp(v, "vc1") ? 0x1412 : !strcmp(v, "mpeg2") ? 0x1411 : 0x1413;
        } else if (!strcmp(a, "--caps") && i + 1 < argc)
            opt.caps = strtoul(argv[++i], NULL, 0);
        else if (!strcmp(a, "--out-format") && i + 1 < argc)
            opt.out_format = strtoul(argv[++i], NULL, 0);
        else if (!strcmp(a, "--sysmem-out"))
            opt.sysmem_out = true;
        else if (!strcmp(a, "--stride-out") && i + 1 < argc)
            opt.stride_out = strtoul(argv[++i], NULL, 0);
        else if (!strcmp(a, "--decw") && i + 1 < argc)
            opt.decw = strtoul(argv[++i], NULL, 0);
        else if (!strcmp(a, "--low700") && i + 1 < argc)
            opt.low700 = strtoul(argv[++i], NULL, 0);
        else if (!strcmp(a, "--uniq"))
            opt.uniq = true;
        else if (!strcmp(a, "--nv12out") && i + 1 < argc)
            opt.nv12out = argv[++i];
        else if (!strcmp(a, "--dump") && i + 1 < argc)
            opt.dump = argv[++i];
        else if (!strcmp(a, "--minor") && i + 1 < argc) {
            opt.minor = strtoul(argv[++i], NULL, 0);
            opt.minor_set = true;
        } else if (!strcmp(a, "--app") && i + 1 < argc) {
            opt.app = strtoul(argv[++i], NULL, 0);
        } else if (!strcmp(a, "--init-method") && i + 2 < argc) {
            if (opt.init_extra_count >= sizeof opt.init_extra / sizeof *opt.init_extra) {
                fprintf(stderr, "too many --init-method entries\n");
                return 2;
            }
            opt.init_extra[opt.init_extra_count++] = (typeof(*opt.init_extra)){
                .method = strtoul(argv[++i], NULL, 0),
                .value = strtoul(argv[++i], NULL, 0),
            };
        } else if (!strcmp(a, "--method") && i + 2 < argc) {
            if (opt.extra_count >= sizeof opt.extra / sizeof *opt.extra) {
                fprintf(stderr, "too many --method entries\n");
                return 2;
            }
            opt.extra[opt.extra_count++] = (typeof(*opt.extra)){
                .method = strtoul(argv[++i], NULL, 0),
                .value = strtoul(argv[++i], NULL, 0),
            };
        } else if (!strcmp(a, "--width") && i + 1 < argc)
            opt.width = strtoul(argv[++i], NULL, 0);
        else if (!strcmp(a, "--height") && i + 1 < argc)
            opt.height = strtoul(argv[++i], NULL, 0);
        else {
            fprintf(stderr, "unknown option %s\n", a);
            return 2;
        }
    }

    struct probe p = {0};
    int rc;

    //find the gpus
    rm_detect detect = {0};
    rc = rm_probe(&detect);
    if (rc)
        return fail("discover", rc);
    detect.version.versionString[sizeof detect.version.versionString - 1] = '\0';
    if (!detect.cards[0].valid)
        return fail("no valid GPU card", ENODEV);

    //check the version
    unsigned branch = 0;
    sscanf(detect.version.versionString, "%u", &branch);
    if (branch != 470) {
        fprintf(stderr, "this probe targets the R470 A06F/MSPPP path only\n");
        return 2;
    }
    unsigned card_index = UINT_MAX;
    for (unsigned i = 0; i < NV_MAX_DEVICES; ++i) {
        if (!detect.cards[i].valid)
            continue;
        if (opt.minor_set ? detect.cards[i].minor_number == opt.minor : card_index == UINT_MAX)
            card_index = i;
    }
    if (card_index == UINT_MAX) {
        fprintf(stderr, "no matching GPU card\n");
        return ENODEV;
    }
    printf("driver=%s gpu_id=0x%x minor=%u dev=%s\n", detect.version.versionString,
           detect.cards[card_index].gpu_id, detect.cards[card_index].minor_number,
           (char*) detect.cards[card_index].dev_name);
    //open the specific gpu
    rc = rm_open(&p.rm, &detect, card_index);
    if (rc)
        return fail("rm_open", rc);

    //gather gpu info
    struct gpu_info gpu = {0};
    report_gpu(&p.rm, &gpu, false);
    bool have_msppp = false, have_ppp = false;

    //check they have a MSPPP class and engine
    for (unsigned i = 0; i < gpu.classes.numClasses; ++i)
        if (gpu.classes.classList[i] == GF100_MSPPP)
            have_msppp = true;
    for (unsigned i = 0; i < gpu.engines.engineCount; ++i)
        if (gpu.engines.engineList[i] == ENGINE_PPP)
            have_ppp = true;
    printf("class 0x90b3 %s, engine 0x20 (PPP) %s\n", have_msppp ? "present" : "MISSING", have_ppp ? "present" : "MISSING");
    if (!have_msppp || !have_ppp)
        return 1;

    /* ---- A06F channel, mirroring the repo's split-path setup ---- */
    NV_MEMORY_VIRTUAL_ALLOCATION_PARAMS va_space = {0};
    NvHandle hVA = H_VA;
    rc = rm_alloc(&p.rm, p.rm.device, &hVA, NV01_MEMORY_VIRTUAL, &va_space, 0);
    if (rc)
        return fail("alloc VA space", rc);

    //allocate and map error notifier
    rc = rm_sysmem_alloc(&p.rm, H_ERRMEM, ERROR_NOTIFIER_BYTES, DRF_DEF(OS02, _FLAGS, _PHYSICALITY, _NONCONTIGUOUS) | DRF_DEF(OS02, _FLAGS, _COHERENCY, _WRITE_BACK), &p.errnote);
    if (rc)
        return fail("alloc error notifier", rc);
    memset(p.errnote.ptr, 0, ERROR_NOTIFIER_BYTES);
    uint64_t err_va;
    rc = rm_map_memory_dma(&p.rm, p.rm.device, hVA, H_ERRMEM, 0, ERROR_NOTIFIER_BYTES,
                           DMA_4KB_VALUE | DMA_COHERENT_VALUE, &err_va);
    if (rc)
        return fail("map error notifier", rc);

    //allocate error context
    NV_CONTEXT_DMA_ALLOCATION_PARAMS error_dma = {
        .flags = DRF_DEF(OS03, _FLAGS, _TYPE, _NOTIFIER) |
                 DRF_DEF(OS03, _FLAGS, _HASH_TABLE, _DISABLE),
        .hMemory = H_ERRMEM,
        .limit = ERROR_NOTIFIER_BYTES - 1,
    };
    NvHandle hErrCtx = H_ERRCTX;
    rc = rm_alloc(&p.rm, p.rm.device, &hErrCtx, NV01_CONTEXT_DMA_FROM_MEMORY, &error_dma, 0);
    if (rc)
        return fail("alloc error ctx-dma", rc);

    //allocate and map push buffer
    rc = rm_sysmem_alloc(&p.rm, H_PBMEM, PUSHBUFFER_BYTES,
                         DRF_DEF(OS02, _FLAGS, _PHYSICALITY, _NONCONTIGUOUS) | DRF_DEF(OS02, _FLAGS, _COHERENCY, _WRITE_COMBINE), &p.pb);
    if (rc)
        return fail("alloc push buffer", rc);
    rc = rm_map_memory_dma(&p.rm, p.rm.device, hVA, H_PBMEM, 0, PUSHBUFFER_BYTES, 0, &p.pb_va);
    if (rc)
        return fail("map push buffer", rc);
    memset(p.pb.ptr, 0, PUSHBUFFER_BYTES);

    //create channel
    union rm_channel_params channel = {0};
    uint64_t ring_va = p.pb_va + PB_RING_OFF;
    void *params = rm_channel_init(&channel, p.rm.major_version, H_ERRCTX, hVA, ring_va,  RING_ENTRIES, 0, ENGINE_PPP);
    if (!params)
        return fail("channel init", ENOTSUP);
    NvHandle hChan = H_CHAN;
    rc = rm_alloc(&p.rm, p.rm.device, &hChan, KEPLER_CHANNEL_GPFIFO_A, params, 0);
    if (rc)
        return fail("alloc A06F channel", rc);

    //bind the PPP engine
    NVA06F_CTRL_BIND_PARAMS bind = { .engineType = ENGINE_PPP };
    rc = rm_control(&p.rm, H_CHAN, NVA06F_CTRL_CMD_BIND, &bind, sizeof bind);
    if (rc)
        return fail("channel bind", rc);

    //configure the scheduler
    NVA06F_CTRL_GPFIFO_SCHEDULE_PARAMS schedule = { .bEnable = NV_TRUE };
    size_t schedule_size = offsetof(NVA06F_CTRL_GPFIFO_SCHEDULE_PARAMS, bSkipEnable);
    rc = rm_control(&p.rm, H_CHAN, NVA06F_CTRL_CMD_GPFIFO_SCHEDULE, &schedule, schedule_size);
    if (rc)
        return fail("channel schedule", rc);

    //make the channel memory accessible to the cpu
    rc = rm_map_cpu(&p.rm, p.rm.subdevice, H_CHAN, USERD_BYTES, &p.userd);
    if (rc)
        return fail("map channel USERD", rc);

    //allocate and map the fence
    rc = rm_sysmem_alloc(&p.rm, H_FENCEMEM, FENCE_BYTES, DRF_DEF(OS02, _FLAGS, _PHYSICALITY, _NONCONTIGUOUS) |
                                                                                                        DRF_DEF(OS02, _FLAGS, _COHERENCY, _CACHED), &p.fence);
    if (rc)
        return fail("alloc fence", rc);
    rc = rm_map_memory_dma(&p.rm, p.rm.subdevice, hVA, H_FENCEMEM, 0, FENCE_BYTES,
                           DMA_4KB_VALUE | DMA_COHERENT_VALUE, &p.fence_va);
    if (rc)
        return fail("map fence", rc);
    memset(p.fence.ptr, 0, FENCE_BYTES);

    /* host semaphore so we know the channel itself is alive */
    uint32_t host[] = {
        PB_INC(0, NVC06F_SEMAPHOREA, 4), (uint32_t)(p.fence_va >> 32), (uint32_t)p.fence_va, 1,
        DRF_DEF(C06F, _SEMAPHORED, _OPERATION, _RELEASE) |
        DRF_DEF(C06F, _SEMAPHORED, _RELEASE_SIZE, _4BYTE) |
        DRF_DEF(C06F, _SEMAPHORED, _RELEASE_WFI, _DIS),
    };
    rc = probe_submit(&p, host, sizeof host / sizeof *host);
    if (rc)
        return fail("submit host semaphore", rc);
    rc = wait_value((const volatile uint32_t *)p.fence.ptr, 1, 3);
    if (rc) {
        printf("host semaphore timeout; error notifier:");
        const uint32_t *err = p.errnote.ptr;
        for (unsigned i = 0; i < 8; ++i)
            printf(" %08x", err[i]);
        putchar('\n');
        return 1;
    }
    printf("A06F channel on engine 0x20 alive\n");
    dump_notifier(&p, "after-host-sem");

    /* ---- MSPPP object ---- */
    NvHandle hMSPPP = H_ENGINE;
    rc = rm_alloc(&p.rm, H_CHAN, &hMSPPP, GF100_MSPPP, NULL, 0);
    if (rc)
        return fail("alloc MSPPP 0x90b3 (NULL params)", rc);
    printf("MSPPP allocated as child of channel (handle 0x%x)\n", hMSPPP);

    //double check we actually got the PPP engine
    NV906F_CTRL_GET_CLASS_ENGINEID_PARAMS engine_id = { .hObject = hMSPPP };
    rc = rm_control(&p.rm, H_CHAN, NV906F_CTRL_GET_CLASS_ENGINEID, &engine_id, sizeof engine_id);
    if (rc)
        return fail("get MSPPP class engine id", rc);
    printf("MSPPP classEngineID = 0x%x\n", engine_id.classEngineID);

    //bind the engine to the channel
    uint32_t bind_pb[64];
    size_t bind_n = 0;
    bind_pb[bind_n++] = PB_INC(SUBCH, NVCA6F_SET_OBJECT, 1);
    bind_pb[bind_n++] = engine_id.classEngineID;
    bind_pb[bind_n++] = PB_INC(SUBCH, NVC9B0_SET_APPLICATION_ID, 1);
    bind_pb[bind_n++] = opt.app;
    if (opt.watchdog) {
        bind_pb[bind_n++] = PB_INC(SUBCH, NVC9B0_SET_WATCHDOG_TIMER, 1);
        bind_pb[bind_n++] = 0x0effffff;
    }
    for (unsigned i = 0; i < opt.init_extra_count; ++i) {
        bind_pb[bind_n++] = PB_INC(SUBCH, opt.init_extra[i].method, 1);
        bind_pb[bind_n++] = opt.init_extra[i].value;
    }
    rc = probe_submit(&p, bind_pb, bind_n);
    if (rc)
        return fail("submit bind", rc);
    usleep(50000);
    dump_notifier(&p, opt.watchdog ? "after-bind+watchdog" : "after-bind");

    rc = run(&p, &opt);

    rm_close(&p.rm);
    return rc;
}