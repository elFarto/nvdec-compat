#ifndef NV_PICTURE_H
#define NV_PICTURE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "video/surface.h"

typedef struct nv_bitstream {
    uint8_t *data;
    size_t size, capacity;
    uint32_t *offsets;
    size_t count, offset_capacity;
    bool fragment_open;
} nv_bitstream;

typedef struct nv_dimensions {
    uint32_t width, height;
} nv_dimensions;

enum { NV_MAX_REFERENCES = 16 };

typedef struct nv_picture {
    nv_dimensions coded;
    nv_surface *target;
    nv_surface *refs[NV_MAX_REFERENCES];
    nv_bitstream stream;
} nv_picture;

#endif
