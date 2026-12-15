#include "dmabuf_display.h"
#include "dmabuf.h"
#include "codec.h"

#include <drm_fourcc.h>
#include <SDL.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <GLES2/gl2ext.h>
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <unistd.h>

enum dmabuf_display_layout {
    DMABUF_DISPLAY_GOB,
    DMABUF_DISPLAY_KEPLER_TILE16X16,
};

struct display_image {
    EGLImageKHR image;
    GLuint texture;
    int export_fd, prime_fd;
};

struct dmabuf_display {
    struct channel *channel;
    EGLDisplay egl;
    EGLContext context;
    EGLSurface pbuffer;
    PFNEGLCREATEIMAGEKHRPROC create_image;
    PFNEGLDESTROYIMAGEKHRPROC destroy_image;
    PFNGLEGLIMAGETARGETTEXTURE2DOESPROC bind_image;
    GLuint program;
    int drm, consumer;
    const uint64_t *src;
    struct channel copy;
    uint64_t linear_va;
    bool native, show_mismatch;
    enum dmabuf_display_layout layout;
    uint64_t modifier;
    unsigned width, height, pitch, uv_offset, depth, count;
    size_t surface_bytes, rgba_bytes;
    struct display_image reference;
    rm_mapping reference_memory;
    uint8_t *rgba;
    struct display_image pictures[];
};

enum { RAW_PITCH = 1024, H_DISPLAY_REFERENCE = 0xd0, H_LINEAR };

static GLuint shader(GLenum type, const char *source)
{
    GLuint id = glCreateShader(type);
    glShaderSource(id, 1, &source, NULL);
    glCompileShader(id);
    GLint success = GL_FALSE;
    glGetShaderiv(id, GL_COMPILE_STATUS, &success);
    if (success)
        return id;
    char log[512];
    glGetShaderInfoLog(id, sizeof log, NULL, log);
    fprintf(stderr, "DMA-BUF display shader: %s\n", log);
    glDeleteShader(id);
    return 0;
}

static GLuint display_program(bool native)
{
    static const char vertex[] =
        "#version 300 es\n"
        "void main() {\n"
        "  vec2 p = vec2((gl_VertexID << 1) & 2, gl_VertexID & 2);\n"
        "  gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);\n"
        "}\n";
    static const char fragment[] =
        "#version 300 es\n"
        "#extension GL_OES_EGL_image_external_essl3 : require\n"
        "precision highp float;\n"
        "precision highp int;\n"
        "uniform highp samplerExternalOES videoBytes, referenceBytes;\n"
        "uniform int pitch, uvOffset, depth, rawPitch, videoHeight, referenceHeight, tileLayout, metric;\n"
        "out vec4 color;\n"
        /* VP9 uses the four-row GOB layout for both planes, at all tested depths. */
        "int offset(ivec2 p, bool tiled, int plane) {\n"
        "  if (!tiled) return p.y * pitch + p.x;\n"
        "  if (tileLayout == 1) {\n"
        "    int field = uvOffset >> (1 + plane);\n"
        "    return (p.y & 1) * field + (p.y / 32) * 16 * pitch\n"
        "         + ((p.y / 2) % 16) * 16 + (p.x / 16) * 256 + p.x % 16;\n"
        "  }\n"
        "  return (p.y / 16) * 16 * pitch + (p.x / 64) * 1024\n"
        "       + ((p.y % 16) / 8) * 512 + ((p.x % 64) / 32) * 256\n"
        "       + ((p.y % 8) / 4) * 128 + ((p.x % 32) / 16) * 64\n"
        "       + (p.y % 4) * 16 + p.x % 16;\n"
        "}\n"
        "int byteAt(highp samplerExternalOES tex, int addr, int height) {\n"
        "  vec2 coord = (vec2(addr % rawPitch, addr / rawPitch) + 0.5) / vec2(rawPitch, height);\n"
        "  return int(round(texture(tex, coord).r * 255.0));\n"
        "}\n"
        "int wordAt(highp samplerExternalOES tex, int addr, int height) {\n"
        "  int lo = byteAt(tex, addr, height);\n"
        "  return depth == 8 ? lo : (lo + 256 * byteAt(tex, addr + 1, height)) >> (16 - depth);\n"
        "}\n"
        "ivec3 sampleYuv(highp samplerExternalOES tex, ivec2 p, bool tiled) {\n"
        "  int stepBytes = depth == 8 ? 1 : 2;\n"
        "  int y = offset(ivec2(p.x * stepBytes, p.y), tiled, 0);\n"
        "  int uv = uvOffset + offset(ivec2((p.x / 2) * 2 * stepBytes, p.y / 2), tiled, 1);\n"
        "  int height = tiled ? videoHeight : referenceHeight;\n"
        "  return ivec3(wordAt(tex, y, height), wordAt(tex, uv, height), wordAt(tex, uv + stepBytes, height));\n"
        "}\n"
        "void main() {\n"
        "  ivec2 p = ivec2(gl_FragCoord.xy);\n"
        "  ivec3 actual = sampleYuv(videoBytes, p, true);\n"
        "  ivec3 expected = sampleYuv(referenceBytes, p, false);\n"
        "  vec3 yuv = vec3(actual) / float(1 << (depth - 8));\n"
        "  float y = (yuv.x - 16.0) / 219.0;\n"
        "  vec2 uv = (yuv.yz - 128.0) / 224.0;\n"
        "  vec3 rgb = y + vec3(1.402 * uv.y, -0.344136 * uv.x - 0.714136 * uv.y, 1.772 * uv.x);\n"
        "  ivec3 difference = abs(actual - expected);\n"
        "  int maxDifference = max(difference.x, max(difference.y, difference.z));\n"
        "  float alpha = metric == 1 ? 1.0 - float(maxDifference) / 255.0 :\n"
        "                             (maxDifference == 0 ? 1.0 : 0.0);\n"
        "  color = vec4(rgb, alpha);\n"
        "}\n";
    static const char native_fragment[] =
        "#version 300 es\n"
        "#extension GL_OES_EGL_image_external_essl3 : require\n"
        "precision highp float;\n"
        "uniform highp samplerExternalOES videoBytes, referenceBytes;\n"
        "uniform bool showReference;\n"
        "out vec4 color;\n"
        "void main() {\n"
        "  vec2 p = gl_FragCoord.xy / vec2(textureSize(videoBytes, 0));\n"
        "  vec3 actual = texture(videoBytes, p).rgb;\n"
        "  vec3 expected = texture(referenceBytes, p).rgb;\n"
        "  vec3 delta = abs(round(actual * 255.0) - round(expected * 255.0));\n"
        "  float maxDelta = max(delta.r, max(delta.g, delta.b));\n"
        "  color = showReference ? vec4(expected, 1.0) : vec4(actual, 1.0 - maxDelta / 255.0);\n"
        "}\n";
    GLuint vs = shader(GL_VERTEX_SHADER, vertex);
    GLuint fs = shader(GL_FRAGMENT_SHADER, native ? native_fragment : fragment);
    GLuint program = 0;
    if (vs && fs) {
        program = glCreateProgram();
        glAttachShader(program, vs);
        glAttachShader(program, fs);
        glLinkProgram(program);
        GLint success;
        glGetProgramiv(program, GL_LINK_STATUS, &success);
        if (!success) {
            char log[512];
            glGetProgramInfoLog(program, sizeof log, NULL, log);
            fprintf(stderr, "DMA-BUF display program: %s\n", log);
            glDeleteProgram(program);
            program = 0;
        }
    }
    glDeleteShader(vs);
    glDeleteShader(fs);
    return program;
}

static int import_image(struct dmabuf_display *d, struct display_image *image, size_t size)
{
    const EGLint attrs[] = {
        EGL_WIDTH, RAW_PITCH, EGL_HEIGHT, size / RAW_PITCH,
        EGL_LINUX_DRM_FOURCC_EXT, DRM_FORMAT_R8,
        EGL_DMA_BUF_PLANE0_FD_EXT, image->prime_fd,
        EGL_DMA_BUF_PLANE0_OFFSET_EXT, 0,
        EGL_DMA_BUF_PLANE0_PITCH_EXT, RAW_PITCH,
        EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT, DRM_FORMAT_MOD_LINEAR,
        EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT, 0,
        EGL_NONE,
    };
    const uint64_t modifier = image == &d->reference ? DRM_FORMAT_MOD_LINEAR : d->modifier;
    const uint32_t fourcc = d->depth == 8 ? DRM_FORMAT_NV12 : d->depth == 10 ? DRM_FORMAT_P010 : DRM_FORMAT_P012;
    const EGLint native_attrs[] = {
        EGL_WIDTH, d->width, EGL_HEIGHT, d->height,
        EGL_LINUX_DRM_FOURCC_EXT, fourcc,
        EGL_DMA_BUF_PLANE0_FD_EXT, image->prime_fd,
        EGL_DMA_BUF_PLANE0_OFFSET_EXT, 0,
        EGL_DMA_BUF_PLANE0_PITCH_EXT, d->pitch,
        EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT, (uint32_t)modifier,
        EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT, modifier >> 32,
        EGL_DMA_BUF_PLANE1_FD_EXT, image->prime_fd,
        EGL_DMA_BUF_PLANE1_OFFSET_EXT, d->uv_offset,
        EGL_DMA_BUF_PLANE1_PITCH_EXT, d->pitch,
        EGL_DMA_BUF_PLANE1_MODIFIER_LO_EXT, (uint32_t)modifier,
        EGL_DMA_BUF_PLANE1_MODIFIER_HI_EXT, modifier >> 32,
        EGL_YUV_COLOR_SPACE_HINT_EXT, EGL_ITU_REC601_EXT,
        EGL_SAMPLE_RANGE_HINT_EXT, EGL_YUV_NARROW_RANGE_EXT,
        EGL_NONE,
    };
    image->image = d->create_image(d->egl, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, NULL,
                                  d->native ? native_attrs : attrs);
    if (image->image == EGL_NO_IMAGE_KHR) {
        fprintf(stderr, "DMA-BUF EGL image import failed (0x%x)\n", eglGetError());
        return -EIO;
    }
    glGenTextures(1, &image->texture);
    glBindTexture(GL_TEXTURE_EXTERNAL_OES, image->texture);
    d->bind_image(GL_TEXTURE_EXTERNAL_OES, image->image);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    return glGetError() == GL_NO_ERROR ? 0 : -EIO;
}

static void close_image(struct dmabuf_display *d, struct display_image *image)
{
    if (image->texture)
        glDeleteTextures(1, &image->texture);
    if (image->image != EGL_NO_IMAGE_KHR)
        d->destroy_image(d->egl, image->image);
    if (image->prime_fd >= 0)
        close(image->prime_fd);
    if (image->export_fd >= 0)
        close(image->export_fd);
}

void dmabuf_display_close(struct dmabuf_display *d)
{
    if (!d)
        return;
    for (unsigned i = 0; i < d->count; ++i)
        close_image(d, &d->pictures[i]);
    close_image(d, &d->reference);
    channel_close(&d->copy);
    if (d->reference_memory.base)
        munmap(d->reference_memory.base, d->reference_memory.maplen);
    if (d->egl != EGL_NO_DISPLAY) {
        if (d->program)
            glDeleteProgram(d->program);
        eglMakeCurrent(d->egl, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        if (d->pbuffer != EGL_NO_SURFACE)
            eglDestroySurface(d->egl, d->pbuffer);
        if (d->context != EGL_NO_CONTEXT)
            eglDestroyContext(d->egl, d->context);
        eglTerminate(d->egl);
    }
    if (d->drm >= 0)
        close(d->drm);
    if (d->consumer >= 0)
        close(d->consumer);
    free(d->rgba);
    free(d);
}

static int open_reference(struct dmabuf_display *d)
{
    const struct rm_device *rm = d->channel->rm;
    size_t bytes = (d->uv_offset + d->pitch * (d->height / 2) + 4095u) & ~4095u;
    int rc = channel_sysmem(d->channel, H_DISPLAY_REFERENCE, bytes, &d->reference_memory);
    if (rc)
        return rc;
    /* R580 on GP106 rejects NV_ESC_EXPORT_TO_DMABUF_FD for this system
     * allocation. Use the same NVKMS/PRIME route as the tiled images. */
    rc = dmabuf_export_kms(rm, d->drm, H_DISPLAY_REFERENCE, bytes, d->pitch, false,
                            &d->reference.export_fd, &d->reference.prime_fd);
    if (rc)
        return rc;
    glUniform1i(glGetUniformLocation(d->program, "referenceHeight"), bytes / RAW_PITCH);
    return import_image(d, &d->reference, bytes);
}

static int open_renderer(struct dmabuf_display *d)
{
    d->egl = dmabuf_open_egl(d->consumer >= 0 ? d->consumer : d->drm);
    if (d->egl == EGL_NO_DISPLAY)
        return -ENODEV;
    d->create_image = (void *)eglGetProcAddress("eglCreateImageKHR");
    d->destroy_image = (void *)eglGetProcAddress("eglDestroyImageKHR");
    d->bind_image = (void *)eglGetProcAddress("glEGLImageTargetTexture2DOES");
    PFNEGLQUERYDMABUFMODIFIERSEXTPROC query = (void *)eglGetProcAddress("eglQueryDmaBufModifiersEXT");
    if (!d->create_image || !d->destroy_image || !d->bind_image || !query)
        return -ENOTSUP;
    EGLuint64KHR modifiers[256];
    EGLint count = 0;
    bool supported = false;
    const uint32_t native_format = d->depth == 8 ? DRM_FORMAT_NV12 : d->depth == 10 ? DRM_FORMAT_P010 : DRM_FORMAT_P012;
    const uint32_t fourcc = d->native ? native_format : DRM_FORMAT_R8;
    const uint64_t modifier = d->native ? d->modifier : DRM_FORMAT_MOD_LINEAR;
    if (query(d->egl, fourcc, 256, modifiers, NULL, &count)) {
        //for (EGLint i = 0; i < count; ++i) {
        //    printf("Got supported DMA-BUF modifier: %lx\n", modifiers[i]);
        //}
        for (EGLint i = 0; i < count; ++i)
            supported |= modifiers[i] == modifier;
    }
    if (!supported && !getenv("KEP_ANY"))
        return -ENOTSUP;

    const EGLint config_attrs[] = {
        EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
        EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_NONE,
    };
    const EGLint context_attrs[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
    const EGLint pbuffer_attrs[] = {EGL_WIDTH, d->width, EGL_HEIGHT, d->height, EGL_NONE};
    EGLConfig config;
    if (!eglBindAPI(EGL_OPENGL_ES_API) ||
        !eglChooseConfig(d->egl, config_attrs, &config, 1, &count) || !count)
        return -EIO;
    d->context = eglCreateContext(d->egl, config, EGL_NO_CONTEXT, context_attrs);
    d->pbuffer = eglCreatePbufferSurface(d->egl, config, pbuffer_attrs);
    if (d->context == EGL_NO_CONTEXT || d->pbuffer == EGL_NO_SURFACE ||
        !eglMakeCurrent(d->egl, d->pbuffer, d->pbuffer, d->context))
        return -EIO;
    if (d->src)
        printf("  peer renderer=%s\n", glGetString(GL_RENDERER));
    d->program = display_program(d->native);
    if (!d->program)
        return -EIO;
    glUseProgram(d->program);
    glUniform1i(glGetUniformLocation(d->program, "videoBytes"), 0);
    glUniform1i(glGetUniformLocation(d->program, "referenceBytes"), 1);
    glUniform1i(glGetUniformLocation(d->program, "pitch"), d->pitch);
    glUniform1i(glGetUniformLocation(d->program, "uvOffset"), d->uv_offset);
    glUniform1i(glGetUniformLocation(d->program, "depth"), d->depth);
    glUniform1i(glGetUniformLocation(d->program, "rawPitch"), RAW_PITCH);
    glUniform1i(glGetUniformLocation(d->program, "videoHeight"), d->surface_bytes / RAW_PITCH);
    glUniform1i(glGetUniformLocation(d->program, "tileLayout"),
                d->layout == DMABUF_DISPLAY_KEPLER_TILE16X16);
    glUniform1i(glGetUniformLocation(d->program, "metric"),
                d->layout == DMABUF_DISPLAY_KEPLER_TILE16X16);
    glDisable(GL_DITHER);
    glViewport(0, 0, d->width, d->height);
    return open_reference(d);
}

static int display_open(struct dmabuf_display **out, struct channel *channel,
                        unsigned width, unsigned height, unsigned uv_offset,
                        unsigned depth, unsigned surfaces, size_t surface_bytes,
                        uint64_t *native_modifier, bool native, bool show_mismatch,
                        const char *node, const uint64_t *va,
                        enum dmabuf_display_layout layout)
{
    if (!width || !height || (width & 1) || (height & 1) || !surface_bytes || surface_bytes % RAW_PITCH)
        return -EINVAL;
    struct dmabuf_display *d = calloc(1, sizeof *d + surfaces * sizeof *d->pictures);
    if (!d)
        return -ENOMEM;
    d->drm = d->consumer = -1;
    d->src = va;
    if (node) {
        d->consumer = open(node, O_RDWR | O_CLOEXEC);
        if (d->consumer < 0) {
            int error = -errno;
            free(d);
            return error;
        }
    }
    d->native = native;
    d->show_mismatch = show_mismatch;
    d->layout = layout;
    d->channel = channel;
    d->count = surfaces;
    d->reference.export_fd = d->reference.prime_fd = -1;
    for (unsigned i = 0; i < surfaces; ++i)
        d->pictures[i].export_fd = d->pictures[i].prime_fd = -1;
    d->depth = depth;
    d->surface_bytes = surface_bytes;
    unsigned sample_bytes = depth == 8 ? 1 : 2;
    d->width = width;
    d->height = height;
    d->pitch = width * sample_bytes;
    d->uv_offset = uv_offset;
    d->rgba_bytes = (size_t)width * height * 4;
    d->rgba = malloc(d->rgba_bytes);
    int rc = !d->rgba ? -ENOMEM : 0;
    if (!rc) {
        uint64_t modifier = 0;
        d->drm = dmabuf_open_device(channel->rm, &modifier);
        if (d->drm < 0)
            rc = d->drm;
        else {
            d->modifier = node ? DRM_FORMAT_MOD_LINEAR : modifier;
            if (native_modifier)
                *native_modifier = modifier;
            rc = open_renderer(d);
        }
    }
    if (rc) {
        dmabuf_display_close(d);
        return rc;
    }
    *out = d;
    return 0;
}

int dmabuf_display_open(struct dmabuf_display **out, struct channel *channel,
                        unsigned width, unsigned height, unsigned uv_offset,
                        unsigned depth, unsigned surfaces, size_t surface_bytes,
                        uint64_t *native_modifier, bool native, bool show_mismatch)
{
    return display_open(out, channel, width, height, uv_offset, depth, surfaces, surface_bytes,
                        native_modifier, native, show_mismatch, NULL, NULL,
                        DMABUF_DISPLAY_GOB);
}

int dmabuf_display_open_peer(struct dmabuf_display **out, struct channel *channel,
                             const char *node, const uint64_t *va, unsigned surfaces,
                             size_t surface_bytes, uint64_t *native_modifier)
{
    return display_open(out, channel, TEST_WIDTH, TEST_HEIGHT, TEST_UV_OFFSET, 8, surfaces,
                        surface_bytes, native_modifier, true, false, node, va,
                        DMABUF_DISPLAY_GOB);
}

int dmabuf_display_open_kepler(struct dmabuf_display **out, struct channel *channel,
                               unsigned width, unsigned height, unsigned uv_offset,
                               unsigned surfaces, size_t surface_bytes)
{
    return display_open(out, channel, width, height, uv_offset, 8, surfaces, surface_bytes,
                        NULL, false, false, NULL, NULL,
                        DMABUF_DISPLAY_KEPLER_TILE16X16);
}

static int show_mismatched_frame(struct dmabuf_display *d, unsigned frame)
{
    uint8_t *reference = malloc(d->rgba_bytes);
    if (!reference)
        return -ENOMEM;
    GLint uniform = glGetUniformLocation(d->program, "showReference");
    glUniform1i(uniform, GL_TRUE);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    glReadPixels(0, 0, d->width, d->height, GL_RGBA, GL_UNSIGNED_BYTE, reference);
    glUniform1i(uniform, GL_FALSE);
    if (glGetError() != GL_NO_ERROR) {
        free(reference);
        return -EIO;
    }

    /* Present the existing readback without changing the current EGL context. */
    SDL_SetHint(SDL_HINT_FRAMEBUFFER_ACCELERATION, "0");
    if (SDL_InitSubSystem(SDL_INIT_VIDEO) < 0) {
        fprintf(stderr, "VP9 mismatch window: %s\n", SDL_GetError());
        free(reference);
        return -EIO;
    }
    const char *format = d->depth == 8 ? "NV12" : d->depth == 10 ? "P010" : "P012";
    char title[160];
    snprintf(title, sizeof title, "VP9 %s frame %u | Native EGL (left) | libvpx (right) | Esc to continue",
             format, frame);
    SDL_Window *window = SDL_CreateWindow(title, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                                          2 * d->width, d->height, 0);
    SDL_Surface *target = window ? SDL_GetWindowSurface(window) : NULL;
    SDL_Surface *actual = SDL_CreateRGBSurfaceWithFormatFrom(d->rgba, d->width, d->height,
                                                             32, d->width * 4, SDL_PIXELFORMAT_RGBA32);
    SDL_Surface *expected = SDL_CreateRGBSurfaceWithFormatFrom(reference, d->width, d->height,
                                                               32, d->width * 4, SDL_PIXELFORMAT_RGBA32);
    SDL_Rect right = { .x = d->width };
    int rc = -EIO;
    if (target && actual && expected &&
        SDL_SetSurfaceBlendMode(actual, SDL_BLENDMODE_NONE) == 0 &&
        SDL_BlitSurface(actual, NULL, target, NULL) == 0 &&
        SDL_BlitSurface(expected, NULL, target, &right) == 0 &&
        SDL_UpdateWindowSurface(window) == 0) {
        SDL_Event event;
        while (SDL_WaitEvent(&event)) {
            if (event.type == SDL_QUIT ||
                (event.type == SDL_WINDOWEVENT && event.window.event == SDL_WINDOWEVENT_CLOSE) ||
                (event.type == SDL_KEYDOWN && event.key.keysym.sym == SDLK_ESCAPE)) {
                rc = 0;
                break;
            }
            if (event.type == SDL_WINDOWEVENT && event.window.event == SDL_WINDOWEVENT_EXPOSED &&
                SDL_UpdateWindowSurface(window) < 0)
                break;
        }
    }
    if (rc)
        fprintf(stderr, "VP9 mismatch window: %s\n", SDL_GetError());
    SDL_FreeSurface(expected);
    SDL_FreeSurface(actual);
    if (window)
        SDL_DestroyWindow(window);
    SDL_QuitSubSystem(SDL_INIT_VIDEO);
    free(reference);
    return rc;
}

static int open_copy_target(struct dmabuf_display *d, struct decode_result *result)
{
    result->step = "open copy channel";
    int rc = channel_open_copy(&d->copy, d->channel);
    if (rc) {
        if (d->copy.step)
            result->step = d->copy.step;
        return rc;
    }
    result->step = "allocate linear copy target";
    rc = channel_sysmem(d->channel, H_LINEAR, d->surface_bytes, NULL);
    if (!rc)
        rc = channel_map(d->channel, H_LINEAR, d->surface_bytes, DMA_4KB | DMA_COHERENT,
                         &d->linear_va);
    return rc ? rc : channel_invalidate(d->channel);
}

int dmabuf_display_compare(struct dmabuf_display *d, unsigned index, NvHandle handle,
                           FILE *reference, struct decode_result *result)
{
    if (index >= d->count)
        return -EINVAL;
    struct display_image *image = &d->pictures[d->src ? 0 : index];
    int rc = 0;
    if (image->image == EGL_NO_IMAGE_KHR) {
        if (d->src) {
            rc = open_copy_target(d, result);
            if (rc)
                return rc;
            handle = H_LINEAR;
        }
        result->step = "export reconstruction and import in EGL";
        /* The diagnostic R8 view uses a byte pitch. Native EGL uses the actual plane pitch. */
        rc = dmabuf_export_kms(d->channel->rm, d->drm, handle, d->surface_bytes,
                                d->native ? d->pitch : RAW_PITCH, d->native && !d->src,
                                &image->export_fd, &image->prime_fd);
        if (!rc)
            rc = import_image(d, image, d->surface_bytes);
        if (rc)
            return rc;
        ++result->display_imports;
    }
    if (d->src) {
        result->step = "detile NV12 into system memory";
        /* Both planes have the same pitch and two-GOB block height. The UV
         * offset is a block-row boundary, so one launch spans padded Y and UV.
         * The previous comparison's glReadPixels completed before reuse. */
        rc = channel_detile(&d->copy, d->src[index], d->linear_va, d->pitch,
                            d->uv_offset / d->pitch + d->height / 2, result->display_copies + 1);
        if (rc)
            return rc;
        ++result->display_copies;
    }
    result->step = "compare DMA-BUF rendering";
    uint8_t *linear = d->reference_memory.ptr;
    size_t y = d->pitch * d->height;
    if (fread(linear, 1, y, reference) != y ||
        fread(linear + d->uv_offset, 1, y / 2, reference) != y / 2)
        return -EIO;
    __asm__ volatile("sfence" ::: "memory");
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_EXTERNAL_OES, d->reference.texture);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_EXTERNAL_OES, image->texture);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    /* Read back the render's comparison mask. The NVDEC allocation stays on the GPU. */
    glReadPixels(0, 0, d->width, d->height, GL_RGBA, GL_UNSIGNED_BYTE, d->rgba);
    if (glGetError() != GL_NO_ERROR)
        return -EIO;
    unsigned different = 0;
    for (size_t i = 3; i < d->rgba_bytes; i += 4) {
        unsigned delta = 255u - d->rgba[i];
        different += delta != 0;
        if ((d->native || d->layout == DMABUF_DISPLAY_KEPLER_TILE16X16) &&
            delta > result->max_delta)
            result->max_delta = delta;
    }
    bool show = d->show_mismatch && different && !result->different;
    result->different += different;
    if (show) {
        result->step = "show VP9 mismatch window";
        rc = show_mismatched_frame(d, result->frames);
        if (rc)
            return rc;
    }
    ++result->frames;
    return 0;
}
