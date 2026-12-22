#ifndef NV_RM_CHANNEL_H
#define NV_RM_CHANNEL_H

#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>

#include "transport.h"
#include "semaphore.h"

#define NV_MAX_CHANNEL_SUBCHANNELS 16u

enum nv_semaphore_method {
    NV_SEM_METHOD_C06F,          /* C06F SEMAPHOREA..D */
    NV_SEM_METHOD_CA6F,          /* CA6F/C56F SEM_ADDR_LO..SEM_EXECUTE */
    NV_SEM_METHOD_VIDEO,         /* C9B0/C7B0/CFB0 SEMAPHORE_A/D release */
    NV_SEM_METHOD_VIDEO_EXECUTE, /* Split Kepler video release via EXECUTE */
};

enum nv_semaphore_op {
    NV_SEM_ACQUIRE,
    NV_SEM_RELEASE,
};

/* Static card-class behavior selected alongside the wire ABI. */
typedef struct rm_channel_ops {
    const char *name;
    bool doorbell;
    bool use_virtual_range;
    uint32_t virtual_range_bytes;
    uint32_t virtual_range_alignment;
    enum nv_semaphore_method host_semaphore;
    uint32_t decoder_watchdog;
    uint32_t reconstruction_watchdog;
    /* STOP_CHANNEL is only issued on architectures where stopping a busy
     * channel is known to leave FIFO scheduling healthy. Kepler is excluded:
     * stopping a stalled video channel there wedges new GPFIFO scheduling
     * with NV_ERR_BUSY_RETRY until reboot. */
    bool supports_stop;
} rm_channel_ops;

const rm_channel_ops *rm_channel_ops_select(enum rm_profile_kind kind);

typedef struct nv_channel_desc {
    uint32_t engine_type; /* 0: select from the device profile */
    uint32_t flags;
    uint32_t ring_entries;
    uint32_t pushbuffer_bytes;
    uint32_t slot_bytes;
} nv_channel_desc;

typedef struct nv_engine {
    rm_device *dev;
    rm_object object;
    uint32_t cls;
    uint32_t class_id;
    uint32_t engine_id;
    uint32_t class_engine_id;
    uint32_t subch;
    bool valid;
} nv_engine;

typedef struct nv_channel {
    rm_device *dev;
    const rm_profile *profile;
    const rm_channel_ops *ops;
    pthread_mutex_t lock;

    rm_object object;
    rm_object usermode;
    rm_memory *userd_memory;
    bool userd_owned;
    rm_memory *pb_memory;
    rm_va_range pb_range;
    bool pb_range_active;

    rm_gpu_mapping pb_map;
    rm_cpu_mapping pb_cpu;
    rm_cpu_mapping usermode_cpu;
    rm_cpu_mapping userd_cpu;
    bool usermode_mapped;
    bool userd_mapped;

    uint64_t pb_va;
    uint64_t ring_va;
    uint32_t ring_entries;
    uint32_t pushbuffer_bytes;
    uint32_t slot_bytes;
    uint32_t ring_offset;
    uint32_t command_offset;
    uint32_t put;
    uint32_t token;

    volatile uint32_t *gpput;
    volatile uint32_t *doorbell;

    nv_engine engines[NV_MAX_CHANNEL_SUBCHANNELS];
    const char *step;
} nv_channel;

typedef struct nv_cmd_writer {
    uint32_t *words;
    size_t capacity;
    size_t count;
} nv_cmd_writer;

void channel_writer_init(nv_cmd_writer *writer, uint32_t *words,
                         size_t capacity);
int channel_write_packet(nv_cmd_writer *writer, uint32_t subch,
                         uint32_t method, const uint32_t *data,
                         uint32_t count);
int channel_encode_set_object(nv_channel *ch,
                             nv_cmd_writer *writer, uint32_t subch,
                             uint32_t class_engine_id);
int channel_encode_semaphore(nv_channel *ch,
                            nv_cmd_writer *writer, uint32_t subch,
                            enum nv_semaphore_method method,
                            enum nv_semaphore_op op,
                            uint64_t address, uint32_t value);

int channel_create(nv_channel **out, rm_device *dev,
                   const nv_channel_desc *desc);
int channel_set_engine(nv_channel *ch, uint32_t subch, uint32_t cls,
                       const void *params, size_t size,
                       nv_engine *out);
/* Disable, unbind and remove the channel from its runlist. If it is busy and
 * immediate is set, RM force-preempts it, falling back to a channel reset if
 * preemption times out. Returns -ENOTSUP where ops->supports_stop is false;
 * callers must quarantine such channels until RM client teardown instead. */
int channel_stop(nv_channel *ch, bool immediate);
int channel_destroy(nv_channel *ch);

int channel_submit(nv_channel *ch, const uint32_t *words, size_t count);
int channel_submit_with_release(nv_channel *ch,
                                const uint32_t *words, size_t count,
                                uint32_t subch,
                                enum nv_semaphore_method method,
                                rm_semaphore *semaphore, uint32_t slot,
                                uint32_t value);
int channel_signal(nv_channel *ch, uint32_t subch,
                   enum nv_semaphore_method method,
                   rm_semaphore *semaphore, uint32_t slot,
                   uint32_t value);
int channel_invalidate_tlb(nv_channel *ch, uint64_t va, uint64_t size);

#endif
