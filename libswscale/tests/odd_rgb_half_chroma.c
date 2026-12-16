/*
 * Scaling a tightly packed odd-width RGB frame to subsampled YUV must not
 * read past the source image. Half-chroma sampling averages two source
 * pixels per output sample; the sample count is rounded up, so the last
 * sample has to stay inside the row (duplicate the last real pixel) rather
 * than load a pixel that was never allocated.
 *
 * Each case places the image so the byte after the last row is unmapped.
 * A read past the image raises SIGSEGV and fails the case. The same
 * conversion of an even width, an upscale that keeps full chroma, and a
 * row with spare stride bytes must also stay inside the image.
 */

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#include "libavutil/frame.h"
#include "libavutil/imgutils.h"
#include "libavutil/pixdesc.h"
#include "libswscale/swscale.h"

typedef struct {
    const char *name;
    enum AVPixelFormat src_fmt;
    enum AVPixelFormat dst_fmt;
    int src_w, src_h, dst_w, dst_h;
    int flags;
    int linesize_align; /* 1: packed tightly. >1: spare bytes in the stride. */
    int use_frame;      /* exercise sws_scale_frame, as the scale filter does. */
} Case;

static const Case cases[] = {
    /* Odd packed RGB, destination no wider than the source: half chroma. */
    { "rgb24-odd-same-bicubic", AV_PIX_FMT_RGB24, AV_PIX_FMT_YUV420P, 5, 2, 5, 2, SWS_BICUBIC, 1, 0 },
    { "rgb24-odd-down-bicubic", AV_PIX_FMT_RGB24, AV_PIX_FMT_YUV420P, 5, 2, 4, 2, SWS_BICUBIC, 1, 0 },
    { "rgb24-odd-yuv422", AV_PIX_FMT_RGB24, AV_PIX_FMT_YUV422P, 5, 2, 5, 2, SWS_BICUBIC, 1, 0 },
    { "bgr24-odd-same-bicubic", AV_PIX_FMT_BGR24, AV_PIX_FMT_YUV420P, 5, 2, 5, 2, SWS_BICUBIC, 1, 0 },
    { "rgb565le-odd", AV_PIX_FMT_RGB565LE, AV_PIX_FMT_YUV420P, 5, 2, 5, 2, SWS_BICUBIC, 1, 0 },
    { "rgb565be-odd", AV_PIX_FMT_RGB565BE, AV_PIX_FMT_YUV420P, 5, 2, 5, 2, SWS_BICUBIC, 1, 0 },
    { "bgr565le-odd", AV_PIX_FMT_BGR565LE, AV_PIX_FMT_YUV420P, 5, 2, 5, 2, SWS_BICUBIC, 1, 0 },
    { "bgr565be-odd", AV_PIX_FMT_BGR565BE, AV_PIX_FMT_YUV420P, 5, 2, 5, 2, SWS_BICUBIC, 1, 0 },
    { "rgb555le-odd", AV_PIX_FMT_RGB555LE, AV_PIX_FMT_YUV420P, 5, 2, 5, 2, SWS_BICUBIC, 1, 0 },
    { "rgb555be-odd", AV_PIX_FMT_RGB555BE, AV_PIX_FMT_YUV420P, 5, 2, 5, 2, SWS_BICUBIC, 1, 0 },
    { "bgr555le-odd", AV_PIX_FMT_BGR555LE, AV_PIX_FMT_YUV420P, 5, 2, 5, 2, SWS_BICUBIC, 1, 0 },
    { "bgr555be-odd", AV_PIX_FMT_BGR555BE, AV_PIX_FMT_YUV420P, 5, 2, 5, 2, SWS_BICUBIC, 1, 0 },
    { "rgb444le-odd", AV_PIX_FMT_RGB444LE, AV_PIX_FMT_YUV420P, 5, 2, 5, 2, SWS_BICUBIC, 1, 0 },
    { "rgb444be-odd", AV_PIX_FMT_RGB444BE, AV_PIX_FMT_YUV420P, 5, 2, 5, 2, SWS_BICUBIC, 1, 0 },
    { "bgr444le-odd", AV_PIX_FMT_BGR444LE, AV_PIX_FMT_YUV420P, 5, 2, 5, 2, SWS_BICUBIC, 1, 0 },
    { "bgr444be-odd", AV_PIX_FMT_BGR444BE, AV_PIX_FMT_YUV420P, 5, 2, 5, 2, SWS_BICUBIC, 1, 0 },
    { "rgb48le-odd", AV_PIX_FMT_RGB48LE, AV_PIX_FMT_YUV420P, 5, 2, 5, 2, SWS_BICUBIC, 1, 0 },
    { "rgb48be-odd", AV_PIX_FMT_RGB48BE, AV_PIX_FMT_YUV420P, 5, 2, 5, 2, SWS_BICUBIC, 1, 0 },
    { "bgr48le-odd", AV_PIX_FMT_BGR48LE, AV_PIX_FMT_YUV420P, 5, 2, 5, 2, SWS_BICUBIC, 1, 0 },
    { "bgr48be-odd", AV_PIX_FMT_BGR48BE, AV_PIX_FMT_YUV420P, 5, 2, 5, 2, SWS_BICUBIC, 1, 0 },
    { "rgba64le-odd", AV_PIX_FMT_RGBA64LE, AV_PIX_FMT_YUV420P, 5, 2, 5, 2, SWS_BICUBIC, 1, 0 },
    { "rgba64be-odd", AV_PIX_FMT_RGBA64BE, AV_PIX_FMT_YUV420P, 5, 2, 5, 2, SWS_BICUBIC, 1, 0 },
    { "bgra64le-odd", AV_PIX_FMT_BGRA64LE, AV_PIX_FMT_YUV420P, 5, 2, 5, 2, SWS_BICUBIC, 1, 0 },
    { "bgra64be-odd", AV_PIX_FMT_BGRA64BE, AV_PIX_FMT_YUV420P, 5, 2, 5, 2, SWS_BICUBIC, 1, 0 },
    { "rgba-odd", AV_PIX_FMT_RGBA, AV_PIX_FMT_YUV420P, 5, 2, 5, 2, SWS_BICUBIC, 1, 0 },
    { "bgra-odd", AV_PIX_FMT_BGRA, AV_PIX_FMT_YUV420P, 5, 2, 5, 2, SWS_BICUBIC, 1, 0 },
    { "argb-odd", AV_PIX_FMT_ARGB, AV_PIX_FMT_YUV420P, 5, 2, 5, 2, SWS_BICUBIC, 1, 0 },
    { "abgr-odd", AV_PIX_FMT_ABGR, AV_PIX_FMT_YUV420P, 5, 2, 5, 2, SWS_BICUBIC, 1, 0 },
    { "x2rgb10le-odd", AV_PIX_FMT_X2RGB10LE, AV_PIX_FMT_YUV420P, 5, 2, 5, 2, SWS_BICUBIC, 1, 0 },
    { "x2bgr10le-odd", AV_PIX_FMT_X2BGR10LE, AV_PIX_FMT_YUV420P, 5, 2, 5, 2, SWS_BICUBIC, 1, 0 },
    { "gbrp-odd", AV_PIX_FMT_GBRP, AV_PIX_FMT_YUV420P, 5, 2, 5, 2, SWS_BICUBIC, 1, 0 },
    { "gbrap-odd", AV_PIX_FMT_GBRAP, AV_PIX_FMT_YUV420P, 5, 2, 5, 2, SWS_BICUBIC, 1, 0 },
    /* Fast bilinear enables half chroma even when the destination is wider. */
    { "rgb24-odd-fast-bilinear-up", AV_PIX_FMT_RGB24, AV_PIX_FMT_YUV420P, 9, 2, 16, 2, SWS_FAST_BILINEAR, 1, 0 },
    { "rgb565le-odd-fast-bilinear-up", AV_PIX_FMT_RGB565LE, AV_PIX_FMT_YUV420P, 9, 2, 16, 2, SWS_FAST_BILINEAR, 1, 0 },
    { "bgra-odd-fast-bilinear-up", AV_PIX_FMT_BGRA, AV_PIX_FMT_YUV420P, 9, 2, 16, 2, SWS_FAST_BILINEAR, 1, 0 },
    { "gbrp-odd-fast-bilinear-up", AV_PIX_FMT_GBRP, AV_PIX_FMT_YUV420P, 9, 2, 16, 2, SWS_FAST_BILINEAR, 1, 0 },
    /* Scale filter entry point, still on the caller's tight buffer. */
    { "rgb24-odd-scale-frame", AV_PIX_FMT_RGB24, AV_PIX_FMT_YUV420P, 5, 2, 5, 2, SWS_BICUBIC, 1, 1 },
    { "gbrp-odd-scale-frame", AV_PIX_FMT_GBRP, AV_PIX_FMT_YUV420P, 5, 2, 5, 2, SWS_BICUBIC, 1, 1 },

    /* These do not take the half-chroma source read. They must not fault. */
    { "rgb24-even-same", AV_PIX_FMT_RGB24, AV_PIX_FMT_YUV420P, 4, 2, 4, 2, SWS_BICUBIC, 1, 0 },
    { "rgb24-odd-up-bicubic", AV_PIX_FMT_RGB24, AV_PIX_FMT_YUV420P, 9, 2, 16, 2, SWS_BICUBIC, 1, 0 },
    { "rgb24-odd-padded-stride", AV_PIX_FMT_RGB24, AV_PIX_FMT_YUV420P, 5, 2, 5, 2, SWS_BICUBIC, 32, 0 },
    { "bgra-even-same", AV_PIX_FMT_BGRA, AV_PIX_FMT_YUV420P, 4, 2, 4, 2, SWS_BICUBIC, 1, 0 },
    { "gbrp-even-same", AV_PIX_FMT_GBRP, AV_PIX_FMT_YUV420P, 4, 2, 4, 2, SWS_BICUBIC, 1, 0 },
};

static void noop_free(void *opaque, uint8_t *data)
{
    (void)opaque;
    (void)data;
}

typedef struct {
    uint8_t *data[4];
    int linesize[4];
    void *map[4];
    size_t map_size[4];
} Image;

static void image_free(Image *img)
{
    int i;
    for (i = 0; i < 4; i++) {
        if (img->map[i] && img->map[i] != MAP_FAILED)
            munmap(img->map[i], img->map_size[i]);
    }
}

/* Map each used plane so the first byte past the plane is unreadable. */
static int image_map(Image *img, enum AVPixelFormat fmt, int w, int h, int align)
{
    int linesize[4] = { 0 };
    ptrdiff_t strides[4];
    size_t sizes[4] = { 0 };
    const AVPixFmtDescriptor *desc = av_pix_fmt_desc_get(fmt);
    long page = sysconf(_SC_PAGESIZE);
    int i, n;

    memset(img, 0, sizeof(*img));
    if (!desc || page <= 0)
        return -1;
    if (av_image_fill_linesizes(linesize, fmt, w) < 0)
        return -1;
    for (i = 0; i < 4; i++) {
        if (linesize[i])
            linesize[i] = FFALIGN(linesize[i], align);
        strides[i] = linesize[i];
        img->linesize[i] = linesize[i];
    }
    if (av_image_fill_plane_sizes(sizes, fmt, h, strides) < 0)
        return -1;

    n = av_pix_fmt_count_planes(fmt);
    for (i = 0; i < n; i++) {
        size_t bytes = sizes[i];
        size_t lead;
        uint8_t *base;

        if (!bytes)
            continue;
        lead = (bytes + (size_t)page - 1) & ~((size_t)page - 1);
        if (lead < (size_t)page)
            lead = (size_t)page;
        img->map_size[i] = lead + (size_t)page;
        img->map[i] = mmap(NULL, img->map_size[i], PROT_READ | PROT_WRITE,
                           MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (img->map[i] == MAP_FAILED)
            return -1;
        if (mprotect((uint8_t *)img->map[i] + lead, (size_t)page, PROT_NONE) < 0)
            return -1;
        base = (uint8_t *)img->map[i] + lead - bytes;
        memset(base, 0x5a, bytes);
        img->data[i] = base;
    }
    return 0;
}

static int run_scale(const Case *cs)
{
    Image src;
    uint8_t *dst_data[4] = { NULL };
    int dst_linesize[4] = { 0 };
    struct SwsContext *sws;
    int ret;

    if (image_map(&src, cs->src_fmt, cs->src_w, cs->src_h, cs->linesize_align) < 0) {
        image_free(&src);
        return 4;
    }
    if (av_image_alloc(dst_data, dst_linesize, cs->dst_w, cs->dst_h, cs->dst_fmt, 32) < 0) {
        image_free(&src);
        return 4;
    }

    sws = sws_getContext(cs->src_w, cs->src_h, cs->src_fmt,
                         cs->dst_w, cs->dst_h, cs->dst_fmt,
                         cs->flags, NULL, NULL, NULL);
    if (!sws) {
        av_freep(&dst_data[0]);
        image_free(&src);
        return 2;
    }

    if (cs->use_frame) {
        AVFrame *in = av_frame_alloc();
        AVFrame *out = av_frame_alloc();
        int i, n;

        if (!in || !out) {
            ret = 4;
            goto frame_done;
        }
        in->format = cs->src_fmt;
        in->width = cs->src_w;
        in->height = cs->src_h;
        memcpy(in->data, src.data, sizeof(in->data));
        memcpy(in->linesize, src.linesize, sizeof(in->linesize));
        n = av_pix_fmt_count_planes(cs->src_fmt);
        for (i = 0; i < n; i++) {
            size_t bytes = (size_t)src.linesize[i] * (size_t)cs->src_h;
            if (!src.data[i])
                continue;
            in->buf[i] = av_buffer_create(src.data[i], bytes, noop_free, NULL, 0);
            if (!in->buf[i]) {
                ret = 4;
                goto frame_done;
            }
        }
        out->format = cs->dst_fmt;
        out->width = cs->dst_w;
        out->height = cs->dst_h;
        if (av_frame_get_buffer(out, 32) < 0) {
            ret = 4;
            goto frame_done;
        }
        ret = sws_scale_frame(sws, out, in);
frame_done:
        av_frame_free(&in);
        av_frame_free(&out);
    } else {
        ret = sws_scale(sws, (const uint8_t *const *)src.data, src.linesize,
                        0, cs->src_h, dst_data, dst_linesize);
    }

    sws_freeContext(sws);
    av_freep(&dst_data[0]);
    image_free(&src);

    if (ret < 0)
        return 3;
    return 0;
}

int main(void)
{
    int i, failed = 0;
    av_log_set_level(AV_LOG_ERROR);

    for (i = 0; i < (int)(sizeof(cases) / sizeof(cases[0])); i++) {
        const Case *cs = &cases[i];
        pid_t pid = fork();
        int status;

        if (pid < 0) {
            fprintf(stderr, "FAIL %s: fork: %s\n", cs->name, strerror(errno));
            failed++;
            continue;
        }
        if (pid == 0) {
            int code = run_scale(cs);
            _exit(code);
        }
        if (waitpid(pid, &status, 0) < 0) {
            fprintf(stderr, "FAIL %s: waitpid: %s\n", cs->name, strerror(errno));
            failed++;
            continue;
        }
        if (WIFSIGNALED(status)) {
            fprintf(stderr, "FAIL %s: read past the source image (signal %d)\n",
                    cs->name, WTERMSIG(status));
            failed++;
        } else if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
            fprintf(stderr, "FAIL %s: converter exited %d\n",
                    cs->name, WIFEXITED(status) ? WEXITSTATUS(status) : -1);
            failed++;
        } else {
            printf("ok %s\n", cs->name);
        }
    }

    if (failed) {
        fprintf(stderr, "%d conversion(s) read past the source image or did not finish\n", failed);
        return 1;
    }
    return 0;
}
