#ifndef NV_DECODER_H
#define NV_DECODER_H

#include "rm/channel.h"
#include "rm/memory.h"
#include "rm/decode_caps.h"
#include "video/picture.h"

typedef struct nv_decoder nv_decoder;

enum nv_output_op {
    NV_OUTPUT_DIRECT,
    NV_OUTPUT_MSPPP,
    NV_OUTPUT_COPY,
};

typedef struct nv_decode_requirements {
    uint32_t fourcc;
    enum nv_output_op output;
} nv_decode_requirements;

/* A zero size denotes an unbound slot. */
typedef struct nv_image_view {
    uint64_t va;
    uint64_t size;
} nv_image_view;

/* Both eager conversion paths currently require matching plane geometry. */
typedef struct nv_bindings {
    nv_layout layout;
    enum nv_output_op output;
    nv_image_view target;
    nv_image_view refs[NV_MAX_REFERENCES];
    nv_image_view dst;
} nv_bindings;

typedef struct nv_decoder_ops {
    const char *name;
    enum nv_decode_codec codec;
    bool (*probe)(const rm_profile *profile, bool cross_gpu);
    int (*open)(nv_decoder *dec);
    int (*requirements)(const nv_decoder *dec, const nv_picture *pic,
                        nv_decode_requirements *out);
    int (*decode)(nv_decoder *dec, const nv_picture *pic,
                  const nv_bindings *bindings);
    void (*close)(nv_decoder *dec);
} nv_decoder_ops;

struct nv_decoder {
    const nv_decoder_ops *ops;
    bool cross_gpu;
    bool opened;
    rm_device *dev;
    nv_dimensions coded;  /* last successful picture */
    nv_channel *channel;
    nv_channel *reconstruct; /* MSPDEC */
    nv_channel *present;     /* MSPPP or copy engine */
    rm_semaphore *done;
    uint32_t sequence;
    rm_memory *memory;
    rm_cpu_mapping cpu;
    rm_gpu_mapping gpu;
    bool failed;
};

const nv_decoder_ops *nv_decoder_select(enum nv_decode_codec codec,
                                        const rm_profile *profile, bool cross_gpu);
int nv_decoder_start(nv_decoder *dec);
void nv_decoder_close(nv_decoder *dec);

void nv_decoder_release(nv_decoder *dec);
int nv_decoder_reserve(nv_decoder *dec, uint64_t bytes);

#endif
