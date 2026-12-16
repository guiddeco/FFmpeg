/*
 * Temporal noise reducer must not write past the heap history buffer.
 *
 * Build with -fsanitize=address. The program drives the pp filter the way
 * an application does: buffer -> pp=tn -> buffersink. A wide frame that
 * av_image_check_size2() accepts is attacker-controlled pixel data. A
 * small frame must still come back out, so a build that never reaches the
 * filter fails closed. Refusing the wide frame before filtering it, or
 * filtering it without an out-of-bounds access, both satisfy the check.
 * AddressSanitizer aborts the process if the history store walks off the
 * allocation.
 */

#include <stdio.h>
#include <string.h>

#include "libavfilter/avfilter.h"
#include "libavfilter/buffersink.h"
#include "libavfilter/buffersrc.h"
#include "libavutil/error.h"
#include "libavutil/frame.h"
#include "libavutil/imgutils.h"
#include "libavutil/opt.h"
#include "libavutil/pixdesc.h"

#if !defined(__SANITIZE_ADDRESS__)
#error temporal_noise_history must be built with -fsanitize=address
#endif

/* Wide enough that a height-only history with a fixed horizontal stride
 * cannot cover the block column. Still accepted by av_image_check_size2().
 * Tall enough that the first block row is not the end-of-picture copy,
 * which reads one line above the destination. */
#define ATTACK_W 262144
#define ATTACK_H 32
#define SAFE_W   96
#define SAFE_H   32

static void log_err(const char *what, int err)
{
    char buf[AV_ERROR_MAX_STRING_SIZE];
    av_strerror(err, buf, sizeof(buf));
    fprintf(stderr, "%s: %s\n", what, buf);
}

static int fill_frame(AVFrame *frame)
{
    const AVPixFmtDescriptor *desc = av_pix_fmt_desc_get(frame->format);
    int p, y;

    if (!desc)
        return AVERROR(EINVAL);

    /* Non-zero samples make the reducer's difference sum depend on the
     * frame. The right edge is the column that walks off a too-small
     * history, so those samples stay distinct from the rest. */
    for (p = 0; p < desc->nb_components && p < 3; p++) {
        int plane_h = frame->height;
        int plane_w = frame->width;
        int x0;

        if (p == 1 || p == 2) {
            plane_h = AV_CEIL_RSHIFT(plane_h, desc->log2_chroma_h);
            plane_w = AV_CEIL_RSHIFT(plane_w, desc->log2_chroma_w);
        }
        for (y = 0; y < plane_h; y++) {
            uint8_t *row = frame->data[p] + (ptrdiff_t)y * frame->linesize[p];
            memset(row, 0x3c, plane_w);
            x0 = plane_w > 16 ? plane_w - 16 : 0;
            memset(row + x0, 0xff, plane_w - x0);
        }
    }
    return 0;
}

/*
 * must_emit: the call has to return a frame (the filter is actually
 * running). Otherwise a clean error from configuration or filtering is
 * success, because the frame was refused before an out-of-bounds store.
 * Any heap overflow aborts under AddressSanitizer and does not return.
 */
static int run_case(const char *name, int w, int h, enum AVPixelFormat fmt,
                    const char *pp_args, int must_emit)
{
    char src_args[256];
    char pp_init[256];
    AVFilterGraph *graph = NULL;
    AVFilterContext *src = NULL, *pp = NULL, *sink = NULL;
    const AVFilter *buffersrc, *pp_filter, *buffersink;
    enum AVPixelFormat pix_fmts[2];
    AVFrame *in = NULL, *out = NULL;
    int ret;

    if (av_image_check_size2(w, h, INT64_MAX, fmt, 0, NULL) < 0) {
        fprintf(stderr, "%s: %dx%d is rejected by av_image_check_size2\n",
                name, w, h);
        return 1;
    }

    /* Quotes keep the pp subfilter string, including its ':' thresholds,
     * as one option value. avfilter_init_str() unquotes it. */
    snprintf(pp_init, sizeof(pp_init), "subfilters='%s'", pp_args);
    snprintf(src_args, sizeof(src_args),
             "video_size=%dx%d:pix_fmt=%s:time_base=1/1:pixel_aspect=1/1",
             w, h, av_get_pix_fmt_name(fmt));

    graph = avfilter_graph_alloc();
    if (!graph) {
        fprintf(stderr, "%s: out of memory allocating the graph\n", name);
        ret = 1;
        goto done;
    }
    graph->nb_threads = 1;

    buffersrc = avfilter_get_by_name("buffer");
    pp_filter = avfilter_get_by_name("pp");
    buffersink = avfilter_get_by_name("buffersink");
    if (!buffersrc || !pp_filter || !buffersink) {
        fprintf(stderr, "%s: buffer, pp, or buffersink is not linked in\n", name);
        ret = 1;
        goto done;
    }

    ret = avfilter_graph_create_filter(&src, buffersrc, "in",
                                       src_args, NULL, graph);
    if (ret < 0) {
        log_err("buffer source", ret);
        ret = 1;
        goto done;
    }
    ret = avfilter_graph_create_filter(&sink, buffersink, "out",
                                       NULL, NULL, graph);
    if (ret < 0) {
        log_err("buffer sink", ret);
        ret = 1;
        goto done;
    }

    pix_fmts[0] = fmt;
    pix_fmts[1] = AV_PIX_FMT_NONE;
    ret = av_opt_set_int_list(sink, "pix_fmts", pix_fmts,
                              AV_PIX_FMT_NONE, AV_OPT_SEARCH_CHILDREN);
    if (ret < 0) {
        log_err("pix_fmts", ret);
        ret = 1;
        goto done;
    }

    ret = avfilter_graph_create_filter(&pp, pp_filter, "pp",
                                       pp_init, NULL, graph);
    if (ret < 0) {
        log_err(pp_init, ret);
        ret = 1;
        goto done;
    }
    ret = avfilter_link(src, 0, pp, 0);
    if (ret < 0) {
        log_err("link src", ret);
        ret = 1;
        goto done;
    }
    ret = avfilter_link(pp, 0, sink, 0);
    if (ret < 0) {
        log_err("link pp", ret);
        ret = 1;
        goto done;
    }

    ret = avfilter_graph_config(graph, NULL);
    if (ret < 0) {
        if (must_emit) {
            log_err(name, ret);
            ret = 1;
            goto done;
        }
        fprintf(stderr, "%s: refused at config (%d) before filtering\n",
                name, ret);
        ret = 0;
        goto done;
    }

    in = av_frame_alloc();
    out = av_frame_alloc();
    if (!in || !out) {
        fprintf(stderr, "%s: out of memory allocating frames\n", name);
        ret = 1;
        goto done;
    }
    in->format = fmt;
    in->width = w;
    in->height = h;
    ret = av_frame_get_buffer(in, 32);
    if (ret < 0) {
        log_err("av_frame_get_buffer", ret);
        ret = 1;
        goto done;
    }
    ret = fill_frame(in);
    if (ret < 0) {
        log_err("fill_frame", ret);
        ret = 1;
        goto done;
    }

    fprintf(stderr, "%s: filtering %dx%d %s with pp=%s\n",
            name, w, h, av_get_pix_fmt_name(fmt), pp_args);
    ret = av_buffersrc_add_frame(src, in);
    in = NULL;
    if (ret < 0) {
        if (must_emit) {
            log_err(name, ret);
            ret = 1;
            goto done;
        }
        fprintf(stderr, "%s: refused while accepting the frame (%d)\n",
                name, ret);
        ret = 0;
        goto done;
    }

    ret = av_buffersink_get_frame(sink, out);
    if (ret < 0) {
        if (must_emit) {
            log_err(name, ret);
            ret = 1;
            goto done;
        }
        fprintf(stderr, "%s: refused while filtering (%d)\n", name, ret);
        ret = 0;
        goto done;
    }

    fprintf(stderr, "%s: produced a frame\n", name);
    ret = 0;

done:
    av_frame_free(&in);
    av_frame_free(&out);
    avfilter_graph_free(&graph);
    return ret;
}

int main(void)
{
    const char *filters[] = {
        "tn:64:128:256",
        "tn:64:128:256/be",
    };
    const enum AVPixelFormat formats[] = {
        AV_PIX_FMT_YUV420P,
        AV_PIX_FMT_YUV444P,
    };
    size_t i, f;
    int failed = 0;

    /* Same reducer on the C path (bitexact disables SIMD) and on the
     * runtime-selected SIMD path. 4:2:0 exercises subsampled chroma;
     * 4:4:4 exercises full-width chroma planes. */
    for (f = 0; f < sizeof(filters) / sizeof(filters[0]); f++) {
        for (i = 0; i < sizeof(formats) / sizeof(formats[0]); i++) {
            char name[128];

            snprintf(name, sizeof(name), "safe %s %s",
                     av_get_pix_fmt_name(formats[i]), filters[f]);
            if (run_case(name, SAFE_W, SAFE_H, formats[i], filters[f], 1))
                failed = 1;

            snprintf(name, sizeof(name), "wide %s %s",
                     av_get_pix_fmt_name(formats[i]), filters[f]);
            if (run_case(name, ATTACK_W, ATTACK_H, formats[i], filters[f], 0))
                failed = 1;
        }
    }

    if (failed) {
        fprintf(stderr, "temporal noise history test failed\n");
        return 1;
    }
    fprintf(stderr, "temporal noise history test passed\n");
    return 0;
}
