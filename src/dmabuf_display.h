#ifndef COMPAT_DMABUF_DISPLAY_H
#define COMPAT_DMABUF_DISPLAY_H

#include "channel.h"
#include <stdio.h>

struct dmabuf_display;
struct decode_result;

/* The renderer imports the original RM surface. Only the independent
 * validation reference is CPU mapped and populated from the fixture. */
int dmabuf_display_open(struct dmabuf_display **out, struct channel *channel,
                        unsigned width, unsigned height, unsigned uv_offset,
                        unsigned depth, unsigned surfaces, size_t surface_bytes,
                        uint64_t *native_modifier, bool native, bool show_mismatch);
/* Kepler 16x16 tiled surfaces are imported as raw linear bytes and sampled by
 * the shader, since no block-linear modifier describes that layout. */
int dmabuf_display_open_kepler(struct dmabuf_display **out, struct channel *channel,
                               unsigned width, unsigned height, unsigned uv_offset,
                               unsigned surfaces, size_t surface_bytes);
/* MPEG-2 interop borrows the decoder's surface VA array until close.
 * The peer samples a reusable linear copy in NVIDIA system memory. */
int dmabuf_display_open_peer(struct dmabuf_display **out, struct channel *channel,
                             const char *node, const uint64_t *va, unsigned surfaces,
                             size_t surface_bytes, uint64_t *native_modifier);
int dmabuf_display_compare(struct dmabuf_display *display, unsigned index, NvHandle handle,
                           FILE *reference, struct decode_result *result);
void dmabuf_display_close(struct dmabuf_display *display);

#endif
