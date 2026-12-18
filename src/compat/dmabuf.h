#ifndef COMPAT_DMABUF_H
#define COMPAT_DMABUF_H
#include "rm.h"
#include "test_runner.h"
#include <EGL/egl.h>

struct drm_preflight {
    const struct rm_device *rm;
    const char *peer;
};

struct test_result dmabuf_preflight(void *context);
int dmabuf_open_device(const struct rm_device *rm, uint64_t *modifier);
EGLDisplay dmabuf_open_egl(int drm);
int dmabuf_alloc_vram(const struct rm_device *rm, NvHandle handle, size_t size);
int dmabuf_export_kms(const struct rm_device *rm, int drm, NvHandle handle,
                       size_t size, unsigned pitch, bool block_linear, int *rm_fd, int *prime_fd);
struct test_result dmabuf_tests(void *context);
#endif
