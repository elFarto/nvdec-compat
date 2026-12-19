/* Test-only interposer for FFmpeg's VAAPI -> DRM PRIME hwmap filter.
 * The supplied fixtures are progressive, visible 640x360, 36 frames.
 * No GL readback or reference handling belongs in the driver. */
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include <EGL/egl.h>
#include <EGL/eglext.h>
#define GL_GLEXT_PROTOTYPES
#include <GL/gl.h>
#include <drm_fourcc.h>
#include <va/va.h>
#include <va/va_drmcommon.h>
#include <xf86drm.h>

enum { WIDTH = 640, HEIGHT = 360, FRAMES = 36 };

static EGLDisplay display;
static EGLContext context;
static void (*bind_image)(GLenum, void *);
static FILE *reference;
static unsigned frame;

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
    CHECK(eglBindAPI(EGL_OPENGL_API));
    context = eglCreateContext(display, EGL_NO_CONFIG_KHR, EGL_NO_CONTEXT, NULL);
    CHECK(context);
}

static void check_plane(const VADRMPRIMESurfaceDescriptor *desc, unsigned plane)
{
    const uint64_t modifier = desc->objects[0].drm_format_modifier;
    CHECK(desc->layers[plane].num_planes == 1);
    CHECK(desc->layers[plane].drm_format == (plane ? DRM_FORMAT_RG88 : DRM_FORMAT_R8));
    CHECK(desc->layers[plane].object_index[0] == 0);
    const EGLAttrib attrs[] = {
        EGL_WIDTH, desc->width >> plane,
        EGL_HEIGHT, desc->height >> plane,
        EGL_LINUX_DRM_FOURCC_EXT, desc->layers[plane].drm_format,
        EGL_DMA_BUF_PLANE0_FD_EXT, desc->objects[0].fd,
        EGL_DMA_BUF_PLANE0_OFFSET_EXT, desc->layers[plane].offset[0],
        EGL_DMA_BUF_PLANE0_PITCH_EXT, desc->layers[plane].pitch[0],
        EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT, (uint32_t)modifier,
        EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT, modifier >> 32,
        EGL_NONE,
    };
    EGLImage image = eglCreateImage(display, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT,
                                    NULL, attrs);
    CHECK(image);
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

    static uint8_t actual[WIDTH * HEIGHT], expected[WIDTH * HEIGHT];
    size_t bytes = sizeof expected >> plane;
    glReadPixels(0, 0, WIDTH >> plane, HEIGHT >> plane,
                 plane ? GL_RG : GL_RED, GL_UNSIGNED_BYTE, actual);
    CHECK(glGetError() == GL_NO_ERROR);
    glDeleteFramebuffers(1, &framebuffer);
    glDeleteTextures(1, &texture);
    eglDestroyImage(display, image);

    CHECK(fread(expected, 1, bytes, reference) == bytes);
    for (size_t i = 0; i < bytes; ++i) {
        if (expected[i] != actual[i]) {
            fprintf(stderr, "frame %u plane %u byte %zu: expected %u, got %u\n",
                    frame, plane, i, expected[i], actual[i]);
            exit(EXIT_FAILURE);
        }
    }
}

VAStatus vaExportSurfaceHandle(VADisplay dpy, VASurfaceID id, uint32_t type,
                               uint32_t flags, void *descriptor)
{
    typeof(&vaExportSurfaceHandle) real = dlsym(RTLD_NEXT, "vaExportSurfaceHandle");
    CHECK(real);
    VAStatus status = real(dpy, id, type, flags, descriptor);
    if (status != VA_STATUS_SUCCESS) {
        return status;
    }
    CHECK(type == VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2);
    const VADRMPRIMESurfaceDescriptor *desc = descriptor;
    CHECK(desc->fourcc == VA_FOURCC_NV12 && desc->num_layers == 2);
    CHECK(desc->width >= WIDTH && desc->height >= HEIGHT);
    if (getenv("NV_TEST_PADDED")) {
        CHECK(desc->width == 704 && desc->height == 448);
    }
    CHECK(desc->num_objects == 1 && frame < FRAMES);
    CHECK(fourcc_mod_is_vendor(desc->objects[0].drm_format_modifier, NVIDIA));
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
    if (++frame == FRAMES) {
        CHECK(fgetc(reference) == EOF && feof(reference));
        fclose(reference);
        eglDestroyContext(display, context);
        eglTerminate(display);
        fprintf(stderr, "Matched %u NV12 frames\n", frame);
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
    if (getenv("NV_TEST_PADDED") && width == WIDTH && height >= HEIGHT) {
        width = 704;
        height = 448;
    }
    return real(dpy, format, width, height, ids, count, attrs, num_attrs);
}

VAStatus vaCreateContext(VADisplay dpy, VAConfigID config, int width, int height,
                         int flags, VASurfaceID *targets, int count, VAContextID *id)
{
    typeof(&vaCreateContext) real = dlsym(RTLD_NEXT, "vaCreateContext");
    CHECK(real);
    if (getenv("NV_TEST_PADDED")) {
        width = 1920;
        height = 1080;
    }
    return real(dpy, config, width, height, flags, targets, count, id);
}
