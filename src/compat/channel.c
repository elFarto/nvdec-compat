#include "../channel.h"

#include <errno.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include "rm_channel_580.h"
#include <class/clc06f.h>
#include <class/clc56f.h>
#include <class/clb0b5sw.h>
#include <classes/dma-copy/clc1b5.h>
#include <class/cl0002.h>
#include <class/cl0040.h>
#include <class/cl0070.h>
#include <class/cl2080.h>
#include <class/cl50a0.h>
#include <class/clc361.h>
#include <class/clc661.h>
#include <ctrl/ctrl0080/ctrl0080dma.h>
#include <ctrl/ctrl906f.h>
#include <ctrl/ctrla06f/ctrla06fgpfifo.h>
#include <ctrl/ctrlc36f.h>

#define SUBCH_COPY 4u

enum { H_VA = 2, H_USERMODE = 8, H_ERRMEM = 0x3f, H_ERRCTX, H_PBMEM, H_PBVIRT,
       H_USERD, H_CHAN, H_FENCEMEM, H_ENGINE = 0x63 };
enum { ERROR_NOTIFIER_BYTES = 0xb0, PUSHBUFFER_BYTES = 0x10000,
       PUSHBUFFER_VIRTUAL_BYTES = 0x1500, USERD_BYTES = 0x200, FENCE_BYTES = 0x1000,
       WORK_SUBMIT_NOTIF_INDEX = 3, PB_RING_OFF = 0x1000, PB_CMD_OFF = 0x2000,
       RING_ENTRIES = 64 };

_Static_assert(sizeof(NV_MEMORY_ALLOCATION_PARAMS) == 0x80 &&
               offsetof(NV_MEMORY_ALLOCATION_PARAMS, numaNode) == 0x78, "memory allocation ABI");
_Static_assert(sizeof(NV_NVDEC_ALLOCATION_PARAMETERS) == 12, "NVDEC allocation ABI");
_Static_assert(PB_CMD_OFF + RING_ENTRIES * PB_SLOT_BYTES <= PUSHBUFFER_BYTES, "command slots");

static void store_fence(void)
{
    __asm__ volatile("sfence" ::: "memory");
}

static int wait_value(const volatile uint32_t *ptr, uint32_t expected)
{
    const struct timespec interval = { .tv_nsec = 1000000 };
    for (unsigned i = 0; i < 2000; ++i) {
        if (*ptr == expected)
            return 0;
        nanosleep(&interval, NULL);
    }
    return -ETIMEDOUT;
}

static int submit(struct channel *c, const uint32_t *words, size_t count,
                  const uint32_t *tail, size_t tail_count)
{
    if (!count || count > PB_SLOT_BYTES / sizeof(*words) - tail_count)
        return -EINVAL;
    unsigned next = (c->put + 1) % RING_ENTRIES;
    _Static_assert(offsetof(Nvc06fControl, GPPut) == offsetof(Nvca6fControl, GPPut),
                   "shared USERD put offset");
    _Static_assert(offsetof(Nvc56fControl, GPPut) == offsetof(Nvca6fControl, GPPut),
                   "Ampere USERD put offset");
    volatile Nvca6fControl *userd = c->userd.ptr;
    /* The suite keeps at most a setup packet and one fenced picture in flight.
     * USERD +0x88 is reserved on CA6F and reads zero on the tested channel. */
    size_t offset = PB_CMD_OFF + c->put * PB_SLOT_BYTES;
    uint64_t va = c->pb_va + offset;
    if (va >> 40)
        return -EOVERFLOW;
    uint32_t *dst = (uint32_t *)((char *)c->pb.ptr + offset);
    memcpy(dst, words, count * sizeof(*words));
    if (tail_count)
        memcpy(dst + count, tail, tail_count * sizeof(*tail));
    count += tail_count;
    uint32_t *ring = (uint32_t *)((char *)c->pb.ptr + PB_RING_OFF);
    ring[c->put * 2] = (uint32_t)va & ~3u;
    ring[c->put * 2 + 1] = (uint32_t)(va >> 32) | ((uint32_t)count << 10);
    store_fence();
    userd->GPPut = next;
    store_fence();
    if (c->usermode.ptr)
        ((volatile uint32_t *)c->usermode.ptr)[NVC361_NOTIFY_CHANNEL_PENDING / 4] = c->token;
    c->put = next;
    return 0;
}

int channel_submit(struct channel *c, const uint32_t *words, size_t count)
{
    return submit(c, words, count, NULL, 0);
}

static int channel_wait(const struct channel *c, size_t offset, uint32_t value)
{
    return wait_value((const volatile uint32_t *)((const char *)c->fence.ptr + offset), value);
}

/* Only one picture is in flight. Waiting for completion also protects the
 * input slot, so no VDPAU-style host acquire or second release is needed. */
int channel_submit_picture(struct channel *c, const uint32_t *words, size_t count,
                           uint32_t value)
{
    enum { DONE = 0x40 };
    uint64_t va = c->fence_va + DONE;
    if (c->profile->reconstruction_class) {
        /* Both split engines release this semaphore on EXECUTE=1.
         * The CUVID value 3 can signal before reconstruction finishes. */
        const uint32_t execute[] = {
            PB_INC(SUBCH_KEPLER_VIDEO, NVC9B0_SEMAPHORE_A, 3), va >> 32, (uint32_t)va, value,
            PB_INC(SUBCH_KEPLER_VIDEO, NVC9B0_EXECUTE, 1), 1,
        };
        int rc = submit(c, words, count, execute, sizeof execute / sizeof *execute);
        return rc ? rc : channel_wait(c, DONE, value);
    }
    const uint32_t release[] = {
        PB_INC(SUBCH_NVDEC, NVC9B0_SEMAPHORE_A, 3), va >> 32, (uint32_t)va, value,
        PB_INC(SUBCH_NVDEC, NVC9B0_SEMAPHORE_D, 1),
        DRF_DEF(C9B0, _SEMAPHORE_D, _OPERATION, _RELEASE) |
        DRF_DEF(C9B0, _SEMAPHORE_D, _STRUCTURE_SIZE, _FOUR),
    };
    _Static_assert(PB_PICTURE_BYTES + sizeof release == PB_SLOT_BYTES, "picture fence");
    int rc = submit(c, words, count, release, sizeof release / sizeof *release);
    return rc ? rc : channel_wait(c, DONE, value);
}

#define CHECK(expr, label) do { c->step = (label); int rc = (expr); if (rc) return rc; } while (0)

enum engine_role { PRIMARY, COPY, RECONSTRUCTION };

static int open_engine(struct channel *c, const struct rm_device *rm, const struct rm_profile *profile,
                       enum engine_role role)
{
    *c = (struct channel){ .rm = rm, .profile = profile, .step = "select channel submission" };
    if (!profile || !profile->suite)
        return -ENOTSUP;
    c->video = profile->video;
    const bool doorbell = profile->usermode != 0;
    bool copy = role == COPY, vp = role == RECONSTRUCTION;
    bool split = profile->reconstruction_class != 0;
    NvU32 engine = copy ? NV2080_ENGINE_TYPE_COPY0 : vp ? NV2080_ENGINE_TYPE_VP : profile->engine;
    /* Independent FIFO resources, shared decoder VA space. */
    const NvHandle base = role * 0x100;
    NvHandle hClient = rm->client, hDev = rm->device, hSub = rm->subdevice;
    NvHandle hVA = H_VA, h;
    uint64_t ring_va;
    /* ---- 2. VA space and usermode (doorbell) ---- */
    NV_MEMORY_VIRTUAL_ALLOCATION_PARAMS va_space = {0};
    if (role == PRIMARY)
        CHECK(rm_alloc(rm, hDev, &hVA, NV01_MEMORY_VIRTUAL, &va_space, 0), "alloc NV01_MEMORY_VIRTUAL");

    if (doorbell) {
        NV_HOPPER_USERMODE_A_PARAMS usermode = { .bBar1Mapping = NV_TRUE };
        h = base + H_USERMODE;
        /* C361 takes no allocation parameters. */
        void *params = profile->usermode == HOPPER_USERMODE_A ? &usermode : NULL;
        CHECK(rm_alloc(rm, hSub, &h, profile->usermode, params, 0), "alloc usermode");
        CHECK(rm_map_cpu(rm, hSub, base + H_USERMODE, NVC361_NV_USERMODE__SIZE, &c->usermode), "map usermode");
    }

    /* ---- 3. error notifier: sysmem + VA map + ctx-dma ---- */
    CHECK(rm_sysmem_alloc(rm, base + H_ERRMEM, ERROR_NOTIFIER_BYTES,
                           SYS_NONCONTIGUOUS | DRF_DEF(OS02, _FLAGS, _COHERENCY, _WRITE_BACK),
                           &c->errnote), "alloc error notifier");
    CHECK(rm_map_memory_dma(rm, hDev, hVA, base + H_ERRMEM, 0, ERROR_NOTIFIER_BYTES, DMA_COHERENT, &c->err_va), "map error notifier");
    NV_CONTEXT_DMA_ALLOCATION_PARAMS error_dma = {
        .flags = DRF_DEF(OS03, _FLAGS, _TYPE, _NOTIFIER) |
                 DRF_DEF(OS03, _FLAGS, _HASH_TABLE, _DISABLE),
        .hMemory = base + H_ERRMEM,
        .limit = ERROR_NOTIFIER_BYTES - 1,
    };
    h = base + H_ERRCTX;
    CHECK(rm_alloc(rm, hDev, &h, NV01_CONTEXT_DMA_FROM_MEMORY, &error_dma, 0), "alloc ctx-dma");

    /* GK104 maps the push buffer directly into the shared VA space. */
    NV_MEMORY_ALLOCATION_PARAMS pb_virtual = {
        .owner = 0x70757368u, /* 'push' owner tag from the trace. */
        .type = NVOS32_TYPE_DMA,
        .flags = NVOS32_ALLOC_FLAGS_VIRTUAL |
                 NVOS32_ALLOC_FLAGS_MEMORY_HANDLE_PROVIDED |
                 NVOS32_ALLOC_FLAGS_ALIGNMENT_FORCE,
        .size = PUSHBUFFER_VIRTUAL_BYTES,
        .alignment = 0x2000,
    };
    h = base + H_PBVIRT;
    if (!split)
        CHECK(rm_alloc(rm, hDev, &h, NV50_MEMORY_VIRTUAL, &pb_virtual, 0),
              "alloc push-buffer virtual range");
    CHECK(rm_sysmem_alloc(rm, base + H_PBMEM, PUSHBUFFER_BYTES,
                           SYS_NONCONTIGUOUS | DRF_DEF(OS02, _FLAGS, _COHERENCY, _WRITE_COMBINE),
                           &c->pb), "alloc push-buffer sysmem");
    CHECK(rm_map_memory_dma(rm, hDev, split ? hVA : base + H_PBVIRT, base + H_PBMEM, 0,
                             PUSHBUFFER_BYTES, 0, &c->pb_va), "map push buffer");
    ring_va = c->pb_va + PB_RING_OFF;
    memset(c->pb.ptr, 0, PUSHBUFFER_BYTES);

    if (doorbell) {
        /* ---- 5. USERD ---- */
        NV_MEMORY_ALLOCATION_PARAMS userd = {
            .owner = hClient,
            .type = NVOS32_TYPE_DMA,
            .flags = NVOS32_ALLOC_FLAGS_PERSISTENT_VIDMEM | NVOS32_ALLOC_FLAGS_ALIGNMENT_FORCE,
            .attr = DRF_DEF(OS32, _ATTR, _PAGE_SIZE, _4KB),
            .size = USERD_BYTES,
            .alignment = USERD_BYTES,
        };
        h = base + H_USERD;
        CHECK(rm_alloc(rm, hDev, &h, NV01_MEMORY_LOCAL_USER, &userd, 0), "alloc USERD");
        CHECK(rm_map_cpu(rm, hSub, base + H_USERD, USERD_BYTES, &c->userd), "map USERD");
    }

    /* ---- 6. the channel ---- */
    union rm_channel_params channel = {0};
    void *params = rm_channel_init(&channel, rm->major_version, base + H_ERRCTX, hVA, ring_va,
                                   RING_ENTRIES, doorbell ? base + H_USERD : 0, engine);
    if (!params)
        return -ENOTSUP;
    h = base + H_CHAN;
    CHECK(rm_alloc(rm, hDev, &h, profile->fifo, params, 0), "alloc channel");

    NVA06F_CTRL_BIND_PARAMS bind = { .engineType = engine };
    CHECK(rm_control(rm, base + H_CHAN, NVA06F_CTRL_CMD_BIND, &bind, sizeof bind), "channel bind");

    NVA06F_CTRL_GPFIFO_SCHEDULE_PARAMS schedule = { .bEnable = NV_TRUE };
    /* R470 predates bSkipEnable and checks the exact control size. */
    size_t schedule_size = rm->major_version == 470 ?
        offsetof(NVA06F_CTRL_GPFIFO_SCHEDULE_PARAMS, bSkipEnable) : sizeof schedule;
    CHECK(rm_control(rm, base + H_CHAN, NVA06F_CTRL_CMD_GPFIFO_SCHEDULE,
                     &schedule, schedule_size), "channel schedule");

    if (!doorbell) {
        /* RM owns the USERD area on A06F and C06F channels. */
        CHECK(rm_map_cpu(rm, hSub, base + H_CHAN, USERD_BYTES, &c->userd),
              "map channel USERD");
    } else {
        NVC36F_CTRL_GPFIFO_SET_WORK_SUBMIT_TOKEN_NOTIF_INDEX_PARAMS notify = { .index = WORK_SUBMIT_NOTIF_INDEX };
        CHECK(rm_control(rm, base + H_CHAN, NVC36F_CTRL_CMD_GPFIFO_SET_WORK_SUBMIT_TOKEN_NOTIF_INDEX, &notify, sizeof notify), "set token notif index");

        NVC36F_CTRL_CMD_GPFIFO_GET_WORK_SUBMIT_TOKEN_PARAMS token = {0};
        CHECK(rm_control(rm, base + H_CHAN, NVC36F_CTRL_CMD_GPFIFO_GET_WORK_SUBMIT_TOKEN, &token, sizeof token), "get work-submit token");
        c->token = token.workSubmitToken;
    }

    h = base + H_ENGINE;
    if (copy) {
        NVB0B5_ALLOCATION_PARAMETERS ce = {
            .version = NVB0B5_ALLOCATION_PARAMETERS_VERSION_1,
            .engineType = engine,
        };
        CHECK(rm_alloc(rm, base + H_CHAN, &h, profile->copy_class, &ce, 0), "alloc copy engine");
    } else if (split) {
        CHECK(rm_alloc(rm, base + H_CHAN, &h, vp ? profile->reconstruction_class : profile->decoder,
                       NULL, 0), "alloc Kepler video object");
    } else {
        NV_NVDEC_ALLOCATION_PARAMETERS decoder = {
            .size = sizeof decoder,
            .engineInstance = NV2080_ENGINE_TYPE_NVDEC_IDX(engine),
        };
        CHECK(rm_alloc(rm, base + H_CHAN, &h, profile->decoder, &decoder, 0), "alloc NVDEC object");
    }
    NV906F_CTRL_GET_CLASS_ENGINEID_PARAMS engine_id = { .hObject = base + H_ENGINE };
    CHECK(rm_control(rm, base + H_CHAN, NV906F_CTRL_GET_CLASS_ENGINEID, &engine_id, sizeof engine_id), "get class engine id");

    /* ---- 8. fence memory ---- */
    CHECK(rm_sysmem_alloc(rm, base + H_FENCEMEM, FENCE_BYTES, SYS_CACHED, &c->fence), "alloc fence memory");
    CHECK(rm_map_memory_dma(rm, hSub, hVA, base + H_FENCEMEM, 0, FENCE_BYTES, DMA_4KB | DMA_COHERENT, &c->fence_va), "map fence memory");
    memset(c->fence.ptr, 0, FENCE_BYTES);

    if (!doorbell) {
        const uint32_t release = DRF_DEF(C06F, _SEMAPHORED, _OPERATION, _RELEASE) |
                                 DRF_DEF(C06F, _SEMAPHORED, _RELEASE_SIZE, _4BYTE) |
                                 DRF_DEF(C06F, _SEMAPHORED, _RELEASE_WFI, _DIS);
        const uint32_t host[] = {
            PB_INC(SUBCH_HOST, NVC06F_SEMAPHOREA, 4), c->fence_va >> 32, (uint32_t)c->fence_va, 1, release,
        };
        CHECK(channel_submit(c, host, sizeof host / sizeof *host), "submit host semaphore");
    } else {
        _Static_assert(NVC56F_SEM_ADDR_LO == NVCA6F_SEM_ADDR_LO &&
                       NVC56F_SEM_EXECUTE_OPERATION_RELEASE == NVCA6F_SEM_EXECUTE_OPERATION_RELEASE &&
                       NVC56F_SET_OBJECT == NVCA6F_SET_OBJECT, "shared host methods");
        const uint32_t host[] = {
            PB_INC(SUBCH_HOST, NVCA6F_SEM_ADDR_LO, 5), (uint32_t)c->fence_va, c->fence_va >> 32, 1, 0, DRF_DEF(CA6F, _SEM_EXECUTE, _OPERATION, _RELEASE),
        };
        CHECK(channel_submit(c, host, sizeof host / sizeof *host), "submit host semaphore");
    }

    CHECK(channel_wait(c, 0, 1), "host semaphore");
    if (split) {
        uint32_t bind_video[] = {
            PB_INC(SUBCH_KEPLER_VIDEO, NVCA6F_SET_OBJECT, 1), engine_id.classEngineID,
            PB_INC(SUBCH_KEPLER_VIDEO, NVC9B0_SET_WATCHDOG_TIMER, 1), vp ? 0x0effffff : 0x13ffffff,
        };
        CHECK(channel_submit(c, bind_video, 4), "bind Kepler video engine");
        return 0;
    }
    if (copy) {
        uint32_t bind_copy[] = { PB_INC(SUBCH_COPY, NVCA6F_SET_OBJECT, 1), engine_id.classEngineID };
        CHECK(channel_submit(c, bind_copy, 2), "bind copy engine");
        return 0;
    }
    uint64_t fence = c->fence_va + 8;
    const uint32_t decoder_bind[] = {
        PB_INC(SUBCH_NVDEC, NVCA6F_SET_OBJECT, 1),  engine_id.classEngineID,
        PB_INC(SUBCH_NVDEC, NVC9B0_SEMAPHORE_A, 3), fence >> 32, (uint32_t)fence, 2,
        PB_INC(SUBCH_NVDEC, NVC9B0_SEMAPHORE_D, 1), DRF_DEF(C9B0, _SEMAPHORE_D, _OPERATION, _RELEASE),
    };
    CHECK(channel_submit(c, decoder_bind, sizeof decoder_bind / sizeof *decoder_bind), "submit NVDEC semaphore");
    CHECK(channel_wait(c, 8, 2), "NVDEC semaphore");
    return 0;
}

int channel_open(struct channel *c, const struct rm_device *rm, const struct rm_profile *profile)
{
    return open_engine(c, rm, profile, PRIMARY);
}

int channel_open_vp(struct channel *c, const struct channel *decoder)
{
    if (!decoder->profile->reconstruction_class)
        return -ENOTSUP;
    return open_engine(c, decoder->rm, decoder->profile, RECONSTRUCTION);
}

int channel_open_copy(struct channel *c, const struct channel *decoder)
{
    if (decoder->profile->copy_class != PASCAL_DMA_COPY_B)
        return -ENOTSUP;
    return open_engine(c, decoder->rm, decoder->profile, COPY);
}

int channel_detile(struct channel *c, uint64_t src, uint64_t dst, unsigned pitch,
                   unsigned rows, uint32_t serial)
{
    enum { DONE = 0x40 };
    uint64_t fence = c->fence_va + DONE;
    uint32_t pb[] = {
        PB_INC(SUBCH_COPY, NVC1B5_SET_SRC_BLOCK_SIZE, 6),
        DRF_DEF(C1B5, _SET_SRC_BLOCK_SIZE, _HEIGHT, _TWO_GOBS) |
        DRF_DEF(C1B5, _SET_SRC_BLOCK_SIZE, _GOB_HEIGHT, _GOB_HEIGHT_FERMI_8),
        pitch, rows, 1, 0, 0,
        PB_INC(SUBCH_COPY, NVC1B5_OFFSET_IN_UPPER, 8),
        src >> 32, (uint32_t)src, dst >> 32, (uint32_t)dst, pitch, pitch, pitch, rows,
        PB_INC(SUBCH_COPY, NVC1B5_SET_SEMAPHORE_A, 3),
        fence >> 32, (uint32_t)fence, serial,
        PB_INC(SUBCH_COPY, NVC1B5_LAUNCH_DMA, 1),
        DRF_DEF(C1B5, _LAUNCH_DMA, _DATA_TRANSFER_TYPE, _NON_PIPELINED) |
        DRF_DEF(C1B5, _LAUNCH_DMA, _FLUSH_ENABLE, _TRUE) |
        DRF_DEF(C1B5, _LAUNCH_DMA, _SEMAPHORE_TYPE, _RELEASE_ONE_WORD_SEMAPHORE) |
        DRF_DEF(C1B5, _LAUNCH_DMA, _SRC_MEMORY_LAYOUT, _BLOCKLINEAR) |
        DRF_DEF(C1B5, _LAUNCH_DMA, _DST_MEMORY_LAYOUT, _PITCH) |
        DRF_DEF(C1B5, _LAUNCH_DMA, _MULTI_LINE_ENABLE, _TRUE),
    };
    int rc = channel_submit(c, pb, sizeof pb / sizeof *pb);
    return rc ? rc : channel_wait(c, DONE, serial);
}

void channel_close(struct channel *c)
{
    rm_mapping *maps[] = { &c->fence, &c->userd, &c->pb, &c->errnote, &c->usermode };
    for (size_t i = 0; i < sizeof maps / sizeof *maps; ++i)
        if (maps[i]->base)
            munmap(maps[i]->base, maps[i]->maplen);
}

int channel_invalidate(const struct channel *c)
{
    NV0080_CTRL_DMA_INVALIDATE_TLB_PARAMS args = {
        .flags = DRF_DEF(0080, _CTRL_DMA_INVALIDATE_TLB, _ALL, _TRUE),
    };
    return rm_control(c->rm, c->rm->device, NV0080_CTRL_CMD_DMA_INVALIDATE_TLB, &args, sizeof args);
}

int channel_map(const struct channel *c, NvHandle handle, size_t bytes, NvU32 flags, uint64_t *va)
{
    return rm_map_memory_dma(c->rm, c->rm->device, H_VA,
                             handle, 0, bytes, flags, va);
}

int channel_sysmem(const struct channel *c, NvHandle handle, size_t size, rm_mapping *map)
{
    return rm_sysmem_alloc(c->rm, handle, size, SYS_CACHED, map);
}

int channel_surface(const struct channel *c, NvHandle handle, size_t size, rm_mapping *map, uint64_t *va)
{
    const struct rm_device *rm = c->rm;
    NV_MEMORY_ALLOCATION_PARAMS params = {
        .owner = 0xf00, /* Owner tag from the captured CPU-mappable surface allocation. */
        .type = NVOS32_TYPE_IMAGE,
        .flags = NVOS32_ALLOC_FLAGS_ALIGNMENT_FORCE |
                 NVOS32_ALLOC_FLAGS_MEMORY_HANDLE_PROVIDED | NVOS32_ALLOC_FLAGS_MAP_NOT_REQUIRED,
        .attr = DRF_DEF(OS32, _ATTR, _PAGE_SIZE, _4KB) |
                DRF_DEF(OS32, _ATTR, _FORMAT, _BLOCK_LINEAR) |
                DRF_DEF(OS32, _ATTR, _COHERENCY, _WRITE_COMBINE),
        .size = size, .alignment = 0x100,
    };
    int rc = rm_alloc(rm, rm->device, &handle, NV01_MEMORY_LOCAL_USER, &params, 0);
    if (rc)
        return rc;
    rc = rm_map_cpu(rm, rm->subdevice, handle, size, map);
    return rc ? rc : channel_map(c, handle, size, DMA_DEFER_TLB | DMA_4KB, va);
}
