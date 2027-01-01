/*
 * Bayer frames smaller than a 2x2 tile must not abort the process.
 *
 * Demosaic needs two source rows and two source columns. A one-row
 * frame is still accepted by context setup, and a slice that covers
 * that whole frame is treated as valid. The conversion wrappers then
 * hit an always-on assertion and abort. These tests require every
 * public scale entry point that reaches those wrappers to refuse the
 * frame and return to the caller.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "libavutil/frame.h"
#include "libavutil/imgutils.h"
#include "libavutil/mem.h"
#include "libavutil/pixdesc.h"
#include "libswscale/swscale.h"

enum Api {
    API_SCALE,
    API_SCALE_FRAME,
};

typedef struct Case {
    const char *name;
    int src_w, src_h, dst_w, dst_h;
    enum AVPixelFormat src_fmt, dst_fmt;
    enum Api api;
    int expect_ok;
} Case;

static int scale_buffers(const Case *cs)
{
    struct SwsContext *ctx = NULL;
    uint8_t *src_data[4] = { NULL };
    uint8_t *dst_data[4] = { NULL };
    int src_linesize[4] = { 0 };
    int dst_linesize[4] = { 0 };
    int ret;

    ctx = sws_getContext(cs->src_w, cs->src_h, cs->src_fmt,
                         cs->dst_w, cs->dst_h, cs->dst_fmt,
                         SWS_BILINEAR, NULL, NULL, NULL);
    if (!ctx)
        return cs->expect_ok ? 2 : 0;

    ret = av_image_alloc(src_data, src_linesize, cs->src_w, cs->src_h, cs->src_fmt, 1);
    if (ret < 0) {
        sws_freeContext(ctx);
        return 3;
    }
    ret = av_image_alloc(dst_data, dst_linesize, cs->dst_w, cs->dst_h, cs->dst_fmt, 1);
    if (ret < 0) {
        av_freep(&src_data[0]);
        sws_freeContext(ctx);
        return 3;
    }
    memset(src_data[0], 0x3c, src_linesize[0] > 0 ? (size_t)src_linesize[0] * cs->src_h : 0);

    ret = sws_scale(ctx, (const uint8_t *const *)src_data, src_linesize,
                    0, cs->src_h, dst_data, dst_linesize);

    av_freep(&src_data[0]);
    av_freep(&dst_data[0]);
    sws_freeContext(ctx);

    if (cs->expect_ok)
        return ret > 0 ? 0 : 4;
    /* A short frame must come back as an error. A non-negative return
     * means the converter accepted the frame. */
    return ret < 0 ? 0 : 5;
}

static int scale_frames(const Case *cs)
{
    struct SwsContext *ctx = NULL;
    AVFrame *src = NULL, *dst = NULL;
    int ret, status = 3;

    ctx = sws_getContext(cs->src_w, cs->src_h, cs->src_fmt,
                         cs->dst_w, cs->dst_h, cs->dst_fmt,
                         SWS_BILINEAR, NULL, NULL, NULL);
    if (!ctx)
        return cs->expect_ok ? 2 : 0;

    src = av_frame_alloc();
    dst = av_frame_alloc();
    if (!src || !dst)
        goto done;

    src->format = cs->src_fmt;
    src->width  = cs->src_w;
    src->height = cs->src_h;
    dst->format = cs->dst_fmt;
    dst->width  = cs->dst_w;
    dst->height = cs->dst_h;
    if (av_frame_get_buffer(src, 1) < 0 || av_frame_get_buffer(dst, 1) < 0)
        goto done;
    if (src->data[0] && src->linesize[0] > 0)
        memset(src->data[0], 0x3c, (size_t)src->linesize[0] * cs->src_h);

    ret = sws_scale_frame(ctx, dst, src);
    if (cs->expect_ok)
        status = ret >= 0 ? 0 : 4;
    else
        status = ret < 0 ? 0 : 5;

done:
    av_frame_free(&src);
    av_frame_free(&dst);
    sws_freeContext(ctx);
    return status;
}

static int attempt(const Case *cs)
{
    if (cs->api == API_SCALE_FRAME)
        return scale_frames(cs);
    return scale_buffers(cs);
}

static int run_case(const Case *cs)
{
    pid_t pid;
    int status;

    pid = fork();
    if (pid < 0) {
        perror(cs->name);
        return 1;
    }
    if (pid == 0)
        _exit(attempt(cs));

    if (waitpid(pid, &status, 0) < 0) {
        perror(cs->name);
        return 1;
    }
    if (WIFSIGNALED(status)) {
        printf("FAIL %s: killed by signal %d\n", cs->name, WTERMSIG(status));
        return 1;
    }
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        printf("FAIL %s: exit %d\n", cs->name,
               WIFEXITED(status) ? WEXITSTATUS(status) : -1);
        return 1;
    }
    printf("PASS %s\n", cs->name);
    return 0;
}

int main(void)
{
    static const Case cases[] = {
        /* Frames large enough for a 2x2 Bayer tile still convert. */
        { "ok-bggr8-rgb24",        8, 2, 8, 2, AV_PIX_FMT_BAYER_BGGR8,    AV_PIX_FMT_RGB24,   API_SCALE,       1 },
        { "ok-bggr16le-rgb48",     8, 2, 8, 2, AV_PIX_FMT_BAYER_BGGR16LE, AV_PIX_FMT_RGB48,   API_SCALE,       1 },
        { "ok-rggb8-yuv420p",      8, 2, 8, 2, AV_PIX_FMT_BAYER_RGGB8,    AV_PIX_FMT_YUV420P, API_SCALE,       1 },
        { "ok-gbrg8-bgra-scaled",  8, 4, 4, 2, AV_PIX_FMT_BAYER_GBRG8,    AV_PIX_FMT_BGRA,    API_SCALE,       1 },
        { "ok-grbg8-rgb24-frame",  8, 2, 8, 2, AV_PIX_FMT_BAYER_GRBG8,    AV_PIX_FMT_RGB24,   API_SCALE_FRAME, 1 },

        /* Height 1: direct wrappers. */
        { "h1-bggr8-rgb24",        8, 1, 8, 1, AV_PIX_FMT_BAYER_BGGR8,    AV_PIX_FMT_RGB24,   API_SCALE,       0 },
        { "h1-rggb8-rgb24",        8, 1, 8, 1, AV_PIX_FMT_BAYER_RGGB8,    AV_PIX_FMT_RGB24,   API_SCALE,       0 },
        { "h1-gbrg8-rgb24",        8, 1, 8, 1, AV_PIX_FMT_BAYER_GBRG8,    AV_PIX_FMT_RGB24,   API_SCALE,       0 },
        { "h1-grbg8-rgb24",        8, 1, 8, 1, AV_PIX_FMT_BAYER_GRBG8,    AV_PIX_FMT_RGB24,   API_SCALE,       0 },
        { "h1-bggr16le-rgb48",     8, 1, 8, 1, AV_PIX_FMT_BAYER_BGGR16LE, AV_PIX_FMT_RGB48,   API_SCALE,       0 },
        { "h1-rggb16be-rgb48",     8, 1, 8, 1, AV_PIX_FMT_BAYER_RGGB16BE, AV_PIX_FMT_RGB48,   API_SCALE,       0 },
        { "h1-gbrg16le-rgb48",     8, 1, 8, 1, AV_PIX_FMT_BAYER_GBRG16LE, AV_PIX_FMT_RGB48,   API_SCALE,       0 },
        { "h1-grbg16be-rgb48",     8, 1, 8, 1, AV_PIX_FMT_BAYER_GRBG16BE, AV_PIX_FMT_RGB48,   API_SCALE,       0 },
        { "h1-bggr8-yuv420p",      8, 1, 8, 1, AV_PIX_FMT_BAYER_BGGR8,    AV_PIX_FMT_YUV420P, API_SCALE,       0 },
        { "h1-rggb16le-yuv420p",   8, 1, 8, 1, AV_PIX_FMT_BAYER_RGGB16LE, AV_PIX_FMT_YUV420P, API_SCALE,       0 },

        /* Height 1: cascaded conversion and the frame API used by filters. */
        { "h1-gbrg8-bgra",         8, 1, 8, 1, AV_PIX_FMT_BAYER_GBRG8,    AV_PIX_FMT_BGRA,    API_SCALE,       0 },
        { "h1-grbg16be-rgb24-scaled", 8, 1, 4, 1, AV_PIX_FMT_BAYER_GRBG16BE, AV_PIX_FMT_RGB24, API_SCALE,    0 },
        { "h1-bggr8-rgb24-frame",  8, 1, 8, 1, AV_PIX_FMT_BAYER_BGGR8,    AV_PIX_FMT_RGB24,   API_SCALE_FRAME, 0 },
        { "h1-gbrg8-yuv420p-frame",8, 1, 8, 1, AV_PIX_FMT_BAYER_GBRG8,    AV_PIX_FMT_YUV420P, API_SCALE_FRAME, 0 },

        /* Width 1 still selects the 2x2 copy. It must not abort either. */
        { "w1-bggr8-rgb24",        1, 2, 1, 2, AV_PIX_FMT_BAYER_BGGR8,    AV_PIX_FMT_RGB24,   API_SCALE,       0 },
        { "w1-rggb16le-rgb48",     1, 2, 1, 2, AV_PIX_FMT_BAYER_RGGB16LE, AV_PIX_FMT_RGB48,   API_SCALE,       0 },
        { "w1-gbrg8-yuv420p",      1, 2, 1, 2, AV_PIX_FMT_BAYER_GBRG8,    AV_PIX_FMT_YUV420P, API_SCALE,       0 },
        { "w1h1-grbg8-rgb24",      1, 1, 1, 1, AV_PIX_FMT_BAYER_GRBG8,    AV_PIX_FMT_RGB24,   API_SCALE,       0 },
        { "w1h1-bggr16be-bgra",    1, 1, 1, 1, AV_PIX_FMT_BAYER_BGGR16BE, AV_PIX_FMT_BGRA,    API_SCALE_FRAME, 0 },
    };
    int failed = 0;
    size_t i;

    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++)
        failed |= run_case(&cases[i]);

    return failed ? 1 : 0;
}
