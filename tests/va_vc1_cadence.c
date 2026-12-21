/* Observe the displayed frames after filtering, including DRM PRIME hwmap.
 * Raw elementary-stream timestamps alone do not describe VC-1 pulldown. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>

#include <libavutil/avutil.h>
#include <libavutil/frame.h>

typedef struct AVCodecContext AVCodecContext;

int avcodec_send_frame(AVCodecContext *ctx, const AVFrame *frame)
{
    int (*send)(AVCodecContext *, const AVFrame *) = dlsym(RTLD_NEXT, "avcodec_send_frame");
    if (!send || (avutil_version() >> 16) != LIBAVUTIL_VERSION_MAJOR) {
        fprintf(stderr, "Cadence test needs headers matching the running FFmpeg\n");
        exit(EXIT_FAILURE);
    }
    int rc = send(ctx, frame);
    if (!rc && frame) {
        if (!(frame->flags & AV_FRAME_FLAG_INTERLACED) ||
            (frame->repeat_pict != 0 && frame->repeat_pict != 1)) {
            fprintf(stderr, "Expected an interlaced picture with two or three fields\n");
            exit(EXIT_FAILURE);
        }
        const char *fields = frame->flags & AV_FRAME_FLAG_TOP_FIELD_FIRST ? "TBT" : "BTB";
        FILE *out = fopen(getenv("NV_TEST_CADENCE"), "a");
        if (!out || fprintf(out, "%.*s\n", 2 + frame->repeat_pict, fields) < 0 || fclose(out)) {
            perror("writing field cadence");
            exit(EXIT_FAILURE);
        }
    }
    return rc;
}
