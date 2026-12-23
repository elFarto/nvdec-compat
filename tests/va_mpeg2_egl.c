/* Test-only interposer for FFmpeg's VAAPI -> DRM PRIME hwmap filter.
 * Default to the MPEG-2 fixtures. VC-1 supplies visible size and frame count.
 * No GL readback or reference handling belongs in the driver. */
#include <dlfcn.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <EGL/egl.h>
#include <EGL/eglext.h>
#define GL_GLEXT_PROTOTYPES
#include <GLES3/gl3.h>
#include <GLES2/gl2ext.h>
#include <drm_fourcc.h>
#include <va/va.h>
#include <va/va_drmcommon.h>
#include <xf86drm.h>

static unsigned visible_width = 640, visible_height = 360, frames = 36;
static uint32_t expected_va_fourcc = VA_FOURCC_NV12;
static uint32_t expected_drm_fourcc = DRM_FORMAT_NV12;
static const char *format_name = "NV12";
static unsigned bytes_per_sample = 1;
static bool format_initialised;

static void initialise_format(void)
{
    if (format_initialised) {
        return;
    }
    format_initialised = true;
    const char *format = getenv("NV_TEST_FORMAT");
    if (!format || !strcmp(format, "nv12")) {
        expected_va_fourcc = VA_FOURCC_NV12;
        expected_drm_fourcc = DRM_FORMAT_NV12;
        format_name = "NV12";
        bytes_per_sample = 1;
    } else if (!strcmp(format, "p010")) {
        expected_va_fourcc = VA_FOURCC_P010;
        expected_drm_fourcc = DRM_FORMAT_P010;
        format_name = "P010";
        bytes_per_sample = 2;
    } else if (!strcmp(format, "p012")) {
        expected_va_fourcc = VA_FOURCC_P012;
        expected_drm_fourcc = DRM_FORMAT_P012;
        format_name = "P012";
        bytes_per_sample = 2;
    } else {
        fprintf(stderr, "unknown NV_TEST_FORMAT %s\n", format);
        exit(EXIT_FAILURE);
    }
}

static EGLDisplay display;
static EGLContext context;
static void (*bind_image)(GLenum, void *);
static FILE *reference;
static unsigned frame;
static unsigned max_delta, peak;
static uint64_t total_delta, samples;

#define CHECK(cond)                                                        \
    do {                                                                   \
        if (!(cond)) {                                                     \
            fprintf(stderr, "frame %u: %s failed at line %d\n", frame,      \
                    #cond, __LINE__);                                      \
            exit(EXIT_FAILURE);                                            \
        }                                                                  \
    } while (0)

static void initialise(void)
{
    const char *node = getenv("NV_TEST_DRM");
    const char *path = getenv("NV_TEST_REFERENCE");
    CHECK(node && path);
    const char *limit = getenv("NV_TEST_MAX_DELTA");
    if (limit) {
        char *end;
        unsigned long value = strtoul(limit, &end, 10);
        CHECK(end != limit && !*end && value <= 255);
        max_delta = value;
    }
    reference = fopen(path, "rb");
    CHECK(reference);

    struct stat st;
    drmDevicePtr drm = NULL;
    CHECK(stat(node, &st) == 0);
    CHECK(drmGetDeviceFromDevId(st.st_rdev, 0, &drm) == 0);
    PFNEGLQUERYDEVICESEXTPROC query = (void *)eglGetProcAddress("eglQueryDevicesEXT");
    PFNEGLQUERYDEVICESTRINGEXTPROC name =
        (void *)eglGetProcAddress("eglQueryDeviceStringEXT");
    bind_image = (void *)eglGetProcAddress("glEGLImageTargetTexture2DOES");
    EGLDeviceEXT devices[32];
    EGLint count;
    CHECK(query && name && bind_image && query(32, devices, &count));
    for (int i = 0; i < count; ++i) {
        const char *primary = name(devices[i], EGL_DRM_DEVICE_FILE_EXT);
        if (primary && drm->nodes[DRM_NODE_PRIMARY] &&
            !strcmp(primary, drm->nodes[DRM_NODE_PRIMARY])) {
            display = eglGetPlatformDisplay(EGL_PLATFORM_DEVICE_EXT, devices[i], NULL);
            break;
        }
    }
    drmFreeDevice(&drm);
    CHECK(display && eglInitialize(display, NULL, NULL));
    bool linear = getenv("NV_TEST_LINEAR") != NULL;
    CHECK(eglBindAPI(linear ? EGL_OPENGL_ES_API : EGL_OPENGL_API));
    const EGLint es[] = { EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE };
    context = eglCreateContext(display, EGL_NO_CONFIG_KHR, EGL_NO_CONTEXT, linear ? es : NULL);
    CHECK(context);
}

/* Linear images can be external-only on R470. Sample the exported plane
 * in a GLES shader and read the visible rectangle from an RGBA8 FBO. */
static GLuint compile_shader(GLenum type, const char *source)
{
    GLuint shader = glCreateShader(type);
    glShaderSource(shader, 1, &source, NULL);
    glCompileShader(shader);
    GLint ok;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[1024];
        glGetShaderInfoLog(shader, sizeof log, NULL, log);
        fprintf(stderr, "%s\n", log);
    }
    CHECK(ok);
    return shader;
}

static void sample_linear(EGLImage image, unsigned plane, unsigned width,
                          unsigned height, uint8_t *actual)
{
    static GLuint program;
    if (!program) {
        GLuint vs = compile_shader(GL_VERTEX_SHADER,
            "#version 300 es\n"
            "void main() { gl_Position = vec4(gl_VertexID == 1 ? 3. : -1.,"
            "gl_VertexID == 2 ? 3. : -1., 0., 1.); }");
        GLuint fs = compile_shader(GL_FRAGMENT_SHADER,
            "#version 300 es\n"
            "#extension GL_OES_EGL_image_external_essl3 : require\n"
            "precision highp float; uniform highp samplerExternalOES src;"
            "uniform vec2 size; out vec4 color;"
            "void main() { color = texture(src, gl_FragCoord.xy / size); }");
        program = glCreateProgram();
        glAttachShader(program, vs);
        glAttachShader(program, fs);
        glLinkProgram(program);
        GLint ok;
        glGetProgramiv(program, GL_LINK_STATUS, &ok);
        CHECK(ok);
        glDeleteShader(vs);
        glDeleteShader(fs);
        glUseProgram(program);
        glDisable(GL_DITHER);
    }
    glUniform2f(glGetUniformLocation(program, "size"), width, height);
    GLuint texture, fb, rb;
    glGenTextures(1, &texture);
    glBindTexture(GL_TEXTURE_EXTERNAL_OES, texture);
    bind_image(GL_TEXTURE_EXTERNAL_OES, image);
    CHECK(glGetError() == GL_NO_ERROR);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glGenFramebuffers(1, &fb);
    glBindFramebuffer(GL_FRAMEBUFFER, fb);
    glGenRenderbuffers(1, &rb);
    glBindRenderbuffer(GL_RENDERBUFFER, rb);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8, visible_width >> plane, visible_height >> plane);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, rb);
    CHECK(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE);
    glViewport(0, 0, visible_width >> plane, visible_height >> plane);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    uint8_t *rgba = malloc(visible_width * visible_height * 4);
    CHECK(rgba);
    glReadPixels(0, 0, visible_width >> plane, visible_height >> plane, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
    CHECK(glGetError() == GL_NO_ERROR);
    unsigned channels = plane ? 2 : 1;
    size_t pixels = (visible_width >> plane) * (visible_height >> plane);
    for (size_t i = 0; i < pixels; ++i) {
        memcpy(actual + i * channels, rgba + i * 4, channels);
    }
    free(rgba);
    glDeleteRenderbuffers(1, &rb);
    glDeleteFramebuffers(1, &fb);
    glDeleteTextures(1, &texture);
}

static unsigned expected_objects(void)
{
    const char *split = getenv("NVD_SPLIT_PLANES");
    return !getenv("NV_TEST_LINEAR") && split && !strcmp(split, "1") ? 2 : 1;
}

static void check_plane(const VADRMPRIMESurfaceDescriptor *desc, unsigned plane)
{
    unsigned object = desc->num_objects == 2 ? plane : 0;
    const uint64_t modifier = desc->objects[object].drm_format_modifier;
    CHECK(modifier == desc->objects[0].drm_format_modifier);
    CHECK(desc->layers[plane].num_planes == 1);
    bool nvidia = strstr((const char *)glGetString(GL_VENDOR), "NVIDIA") != NULL;
    uint32_t uv = bytes_per_sample == 1 ? (nvidia ? DRM_FORMAT_RG88 : DRM_FORMAT_GR88)
                                        : (fourcc_mod_is_vendor(modifier, NVIDIA) ? DRM_FORMAT_RG1616 : DRM_FORMAT_GR1616);
    uint32_t plane_format = plane ? uv : (bytes_per_sample == 1 ? DRM_FORMAT_R8 : DRM_FORMAT_R16);
    CHECK(desc->layers[plane].drm_format == plane_format);
    CHECK(desc->layers[plane].object_index[0] == object);
    if (desc->num_objects == 2) {
        CHECK(desc->layers[plane].offset[0] == 0);
        CHECK(desc->objects[object].size && !(desc->objects[object].size & 0xffff));
    }
    const EGLAttrib attrs[] = {
        EGL_WIDTH, desc->width >> plane,
        EGL_HEIGHT, desc->height >> plane,
        EGL_LINUX_DRM_FOURCC_EXT, desc->layers[plane].drm_format,
        EGL_DMA_BUF_PLANE0_FD_EXT, desc->objects[object].fd,
        EGL_DMA_BUF_PLANE0_OFFSET_EXT, desc->layers[plane].offset[0],
        EGL_DMA_BUF_PLANE0_PITCH_EXT, desc->layers[plane].pitch[0],
        EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT, (uint32_t)modifier,
        EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT, modifier >> 32,
        EGL_NONE,
    };
    EGLImage image = eglCreateImage(display, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT,
                                    NULL, attrs);
    if (!image) {
        fprintf(stderr, "plane %u EGL error %#x\n", plane, eglGetError());
    }
    CHECK(image);
    size_t bytes = (size_t)((visible_width * visible_height) >> plane) * bytes_per_sample;
    uint8_t *actual = malloc(bytes), *expected = malloc(bytes);
    CHECK(actual && expected);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    if (modifier == DRM_FORMAT_MOD_LINEAR) {
        sample_linear(image, plane, desc->width >> plane, desc->height >> plane, actual);
    } else {
        GLuint texture;
        glGenTextures(1, &texture);
        glBindTexture(GL_TEXTURE_2D, texture);
        bind_image(GL_TEXTURE_2D, image);
        CHECK(glGetError() == GL_NO_ERROR);

        /* On GP106/R470 glGetTexImage returns zeros for these EGL images.
         * Attach the full plane and read only the visible rectangle. */
        GLuint framebuffer;
        glGenFramebuffers(1, &framebuffer);
        glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                               GL_TEXTURE_2D, texture, 0);
        CHECK(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE);

        glReadPixels(0, 0, visible_width >> plane, visible_height >> plane,
                     plane ? GL_RG : GL_RED,
                     bytes_per_sample == 2 ? GL_UNSIGNED_SHORT : GL_UNSIGNED_BYTE,
                     actual);
        CHECK(glGetError() == GL_NO_ERROR);
        glDeleteFramebuffers(1, &framebuffer);
        glDeleteTextures(1, &texture);
    }
    eglDestroyImage(display, image);

    CHECK(fread(expected, 1, bytes, reference) == bytes);
    for (size_t i = 0; i < bytes; ++i) {
        unsigned delta = abs(expected[i] - actual[i]);
        total_delta += delta;
        if (delta > peak) {
            peak = delta;
        }
        if (delta > max_delta) {
            fprintf(stderr, "frame %u plane %u byte %zu: expected %u, got %u\n",
                    frame, plane, i, expected[i], actual[i]);
            exit(EXIT_FAILURE);
        }
    }
    samples += bytes;
    free(actual);
    free(expected);
}

/* Hold the original composed exports across context creation and decode.
 * FFmpeg subsequently requests separate layers in display order. */
static struct {
    VASurfaceID id;
    VADRMPRIMESurfaceDescriptor desc;
} early[16];
static VASurfaceID pool[16];
static unsigned used;
static unsigned published;
static bool created_context;
static unsigned seen_sizes;

static bool mixed_sizes(void)
{
    const char *mode = getenv("NV_TEST_PADDED");
    return mode && !strcmp(mode, "mixed");
}

static void publish_target(VADisplay dpy, VASurfaceID id)
{
    typeof(&vaExportSurfaceHandle) publish = dlsym(RTLD_NEXT, "vaExportSurfaceHandle");
    CHECK(publish && published < sizeof pool / sizeof *pool);
    VADRMPRIMESurfaceDescriptor *desc = &early[published].desc;
    CHECK(publish(dpy, id, VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2,
                  VA_EXPORT_SURFACE_READ_ONLY | VA_EXPORT_SURFACE_COMPOSED_LAYERS,
                  desc) == VA_STATUS_SUCCESS);
    CHECK(desc->num_objects == expected_objects() && desc->num_layers == 1);
    CHECK(desc->fourcc == expected_va_fourcc);
    CHECK(desc->layers[0].drm_format == expected_drm_fourcc && desc->layers[0].num_planes == 2);
    early[published++].id = id;
}

VAStatus vaExportSurfaceHandle(VADisplay dpy, VASurfaceID id, uint32_t type,
                               uint32_t flags, void *descriptor)
{
    initialise_format();
    typeof(&vaExportSurfaceHandle) real = dlsym(RTLD_NEXT, "vaExportSurfaceHandle");
    CHECK(real);
    VAStatus status = real(dpy, id, type, flags, descriptor);
    if (status != VA_STATUS_SUCCESS) {
        return status;
    }
    CHECK(type == VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2);
    VADRMPRIMESurfaceDescriptor view = *(VADRMPRIMESurfaceDescriptor *)descriptor;
    const VADRMPRIMESurfaceDescriptor *desc = &view;
    CHECK(desc->fourcc == expected_va_fourcc && desc->num_layers == 2);
    if (!frame && getenv("NV_TEST_VIDEO")) {
        CHECK(sscanf(getenv("NV_TEST_VIDEO"), "%ux%ux%u", &visible_width,
                     &visible_height, &frames) == 3);
        CHECK(visible_width && visible_width <= 4096 && !(visible_width & 1));
        CHECK(visible_height && visible_height <= 4096 && !(visible_height & 1) && frames);
    }
    CHECK(desc->width >= visible_width && desc->height >= visible_height);
    CHECK(desc->num_objects == expected_objects() && frame < frames);
    if (getenv("NV_TEST_PADDED")) {
        unsigned i = 0;
        while (i < published && early[i].id != id) {
            ++i;
        }
        CHECK(i < published);
        const VADRMPRIMESurfaceDescriptor *first = &early[i].desc;
        CHECK(desc->width == first->width && desc->height == first->height);
        seen_sizes |= desc->width == 704 ? 1u : 2u;
        for (unsigned obj = 0; obj < desc->num_objects; ++obj) {
            CHECK(first->objects[obj].fd != desc->objects[obj].fd);
            CHECK(fcntl(desc->objects[obj].fd, F_GETFD) == FD_CLOEXEC);
            struct stat before, after;
            CHECK(fstat(first->objects[obj].fd, &before) == 0);
            CHECK(fstat(desc->objects[obj].fd, &after) == 0);
            CHECK(before.st_dev == after.st_dev && before.st_ino == after.st_ino);
            CHECK(first->objects[obj].drm_format_modifier == desc->objects[obj].drm_format_modifier);
            CHECK(first->objects[obj].size == desc->objects[obj].size);
            view.objects[obj].fd = first->objects[obj].fd;
        }
        for (unsigned plane = 0; plane < 2; ++plane) {
            CHECK(first->layers[0].object_index[plane] == desc->layers[plane].object_index[0]);
            CHECK(first->layers[0].pitch[plane] == desc->layers[plane].pitch[0]);
            CHECK(first->layers[0].offset[plane] == desc->layers[plane].offset[0]);
        }
    }
    if (getenv("NV_TEST_LINEAR")) {
        CHECK(desc->objects[0].drm_format_modifier == DRM_FORMAT_MOD_LINEAR);
    } else {
        CHECK(fourcc_mod_is_vendor(desc->objects[0].drm_format_modifier, NVIDIA));
    }
    CHECK(vaSyncSurface(dpy, id) == VA_STATUS_SUCCESS);
    if (!frame) {
        initialise();
    }
    CHECK(eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, context));
    if (!frame) {
        fprintf(stderr, "EGL renderer %s, modifier %#llx\n", glGetString(GL_RENDERER),
                (unsigned long long)desc->objects[0].drm_format_modifier);
    }
    check_plane(desc, 0);
    check_plane(desc, 1);
    CHECK(eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT));
    if (++frame == frames) {
        CHECK(!mixed_sizes() || seen_sizes == 3);
        CHECK(fgetc(reference) == EOF && feof(reference));
        fclose(reference);
        for (unsigned i = 0; i < published; ++i) {
            for (unsigned j = 0; j < early[i].desc.num_objects; ++j) {
                close(early[i].desc.objects[j].fd);
            }
        }
        if (used < published) {
            CHECK(vaDestroySurfaces(dpy, pool + used, published - used) == VA_STATUS_SUCCESS);
        }
        eglDestroyContext(display, context);
        eglTerminate(display);
        if (max_delta) {
            fprintf(stderr, "%s peak delta %u, mean absolute error %.6f\n",
                    format_name, peak, (double)total_delta / samples);
        }
        fprintf(stderr, "Matched %u %s frames\n", frame, format_name);
    }
    return status;
}

/* Exercise independent context limits, allocation geometry and coded size
 * without changing the bitstream or the driver's production entry points. */
VAStatus vaCreateSurfaces(VADisplay dpy, unsigned format, unsigned width,
                          unsigned height, VASurfaceID *ids, unsigned count,
                          VASurfaceAttrib *attrs, unsigned num_attrs)
{
    typeof(&vaCreateSurfaces) real = dlsym(RTLD_NEXT, "vaCreateSurfaces");
    CHECK(real);
    if (!getenv("NV_TEST_PADDED")) {
        return real(dpy, format, width, height, ids, count, attrs, num_attrs);
    }
    /* FFmpeg can request additional targets lazily. Supply them from a
     * fixed pool to exercise clients that publish every surface up front. */
    CHECK(format == VA_RT_FORMAT_YUV420 && width == visible_width && height >= visible_height);
    if (!published) {
        CHECK(!created_context);
        unsigned capacity = sizeof pool / sizeof *pool;
        CHECK(real(dpy, format, 704, 448, pool, 1, attrs, num_attrs) == VA_STATUS_SUCCESS);
        publish_target(dpy, pool[0]);
        CHECK(early[0].desc.width == 704 && early[0].desc.height == 448);

        /* Use the first export to learn the device's native modifier. The
         * remaining targets must find it after an unsupported candidate. */
        uint64_t native = early[0].desc.objects[0].drm_format_modifier;
        uint64_t modifiers[] = { DRM_FORMAT_MOD_INVALID, DRM_FORMAT_MOD_LINEAR, native };
        VADRMFormatModifierList lists[sizeof pool / sizeof *pool];
        for (unsigned i = 0; i < capacity - 1; ++i) {
            lists[i] = (VADRMFormatModifierList){ .num_modifiers = 3, .modifiers = modifiers };
        }
        VASurfaceAttrib *extended = calloc(num_attrs + 1, sizeof *extended);
        CHECK(extended);
        if (num_attrs) {
            memcpy(extended, attrs, num_attrs * sizeof *extended);
        }
        extended[num_attrs] = (VASurfaceAttrib){
            .type = VASurfaceAttribDRMFormatModifiers,
            .flags = VA_SURFACE_ATTRIB_SETTABLE,
            .value = { .type = VAGenericValueTypePointer, .value.p = lists },
        };
        /* Both sizes have a 704-byte pitch and 448 padded luma rows. */
        unsigned w = mixed_sizes() ? 672 : 704;
        unsigned h = mixed_sizes() ? 416 : 448;
        CHECK(real(dpy, format, w, h, pool + 1, capacity - 1, extended, num_attrs + 1)
              == VA_STATUS_SUCCESS);
        free(extended);
        memset(modifiers, 0xff, sizeof modifiers);
        for (unsigned i = 1; i < capacity; ++i) {
            publish_target(dpy, pool[i]);
            CHECK(early[i].desc.width == w && early[i].desc.height == h);
            CHECK(early[i].desc.objects[0].drm_format_modifier == native);
        }
    }
    CHECK(count <= published - used);
    memcpy(ids, pool + used, count * sizeof *ids);
    used += count;
    return VA_STATUS_SUCCESS;
}

VAStatus vaCreateContext(VADisplay dpy, VAConfigID config, int width, int height,
                         int flags, VASurfaceID *targets, int count, VAContextID *id)
{
    typeof(&vaCreateContext) real = dlsym(RTLD_NEXT, "vaCreateContext");
    CHECK(real);
    if (getenv("NV_TEST_PADDED")) {
        CHECK(published > 0);
        fprintf(stderr, "Exported %u surfaces before vaCreateContext\n", published);
        created_context = true;
        width = 1920;
        height = 1080;
    }
    return real(dpy, config, width, height, flags, targets, count, id);
}
