#ifndef COMPAT_AV1_STREAM_H
#define COMPAT_AV1_STREAM_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#define GST_USE_UNSTABLE_API
#include <gst/codecparsers/gstav1parser.h>

struct av1_cdf_state {
    unsigned reconstruction; /* Zero selects the default coefficient tables. */
    unsigned default_category;
};

struct av1_stream_picture {
    const GstAV1SequenceHeaderOBU *sequence;
    const GstAV1FrameHeaderOBU *header;
    const uint8_t *tile;
    size_t tile_bytes;
    /* One-based reconstruction IDs. Zero denotes an unoccupied slot. */
    unsigned reconstruction, references[7], primary_reference, display;
    struct av1_cdf_state input_cdf, saved_cdf;
};

typedef int (*av1_picture_fn)(const struct av1_stream_picture *, void *);
int av1_read_ivf(FILE *input, av1_picture_fn picture, void *context);

#endif
