#ifndef NV_DECODER_H
#define NV_DECODER_H

#include "rm/channel.h"
#include "rm/memory.h"
#include "picture.h"

enum { NVDEC_SUBCHANNEL = 2 };
enum { NVDEC_DECODED, NVDEC_COPIED };

typedef struct nv_decoder {
    rm_device *dev;
    nv_dimensions coded;  /* current submission, or last successful picture */
    nv_channel *channel;
    nv_channel *reconstruct; /* Kepler MSPDEC */
    nv_channel *present;     /* MSPPP or copy engine */
    rm_semaphore *done;
    uint32_t sequence;
    rm_memory *memory;
    rm_cpu_mapping cpu;
    rm_gpu_mapping gpu;
    bool failed;
} nv_decoder;

int nv_decoder_open(nv_decoder *dec, rm_device *dev, uint32_t application);
void nv_decoder_close(nv_decoder *dec);
int nv_decoder_reserve(nv_decoder *dec, uint64_t bytes);
int nv_decoder_submit(nv_decoder *dec, const nv_cmd_writer *writer,
                      const nv_surface *target, const nv_layout *layout);
int nv_decoder_method(nv_cmd_writer *writer, uint32_t method, uint32_t value);

#endif
