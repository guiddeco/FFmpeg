/*
 * This file is part of FFmpeg.
 *
 * FFmpeg is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * FFmpeg is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with FFmpeg; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA
 */

/*
 * Scaling a valid frame must not read past the bytes the caller allocated
 * for each source plane. A tightly packed row (stride == plane width) is a
 * supported sws_scale() input. These cases fail while the horizontal scaler
 * loads past that row.
 *
 * Not covered here: SWS_FAST_BILINEAR (ff_hyscale_fast_*), and the NEON,
 * Altivec, and VSX horizontal scalers. Those are fed by the same filter
 * setup but are not executed on this host.
 */

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#include "libavutil/cpu.h"
#include "libavutil/imgutils.h"
#include "libavutil/pixdesc.h"
#include "libswscale/swscale.h"

enum {
    CPU_NATIVE = 0,
    CPU_MMX_ONLY = 1,
};

typedef struct ScaleCase {
    const char *name;
    enum AVPixelFormat src_fmt;
    enum AVPixelFormat dst_fmt;
    int src_w, src_h, dst_w, dst_h;
    int flags;
    int cpu_mode;
    int tight;
} ScaleCase;

static const ScaleCase cases[] = {
    { "control padded gray8", AV_PIX_FMT_GRAY8, AV_PIX_FMT_GRAY8,
      64, 8, 32, 8, SWS_BICUBIC, CPU_NATIVE, 0 },

    { "gray8 bicubic native", AV_PIX_FMT_GRAY8, AV_PIX_FMT_GRAY8,
      2, 2, 8, 2, SWS_BICUBIC, CPU_NATIVE, 1 },
    { "gray8 point c", AV_PIX_FMT_GRAY8, AV_PIX_FMT_GRAY8,
      2, 4, 16, 4, SWS_POINT, CPU_MMX_ONLY, 1 },

    { "yuv420p bicubic native", AV_PIX_FMT_YUV420P, AV_PIX_FMT_YUV420P,
      2, 2, 8, 4, SWS_BICUBIC, CPU_NATIVE, 1 },
    { "yuv420p bicubic c", AV_PIX_FMT_YUV420P, AV_PIX_FMT_YUV420P,
      2, 2, 8, 4, SWS_BICUBIC, CPU_MMX_ONLY, 1 },

    { "gray8 to gray16 native", AV_PIX_FMT_GRAY8, AV_PIX_FMT_GRAY16LE,
      2, 4, 8, 4, SWS_BILINEAR, CPU_NATIVE, 1 },
    { "gray8 to gray16 c", AV_PIX_FMT_GRAY8, AV_PIX_FMT_GRAY16LE,
      2, 4, 8, 4, SWS_BILINEAR, CPU_MMX_ONLY, 1 },

    { "gray16 to gray8 native", AV_PIX_FMT_GRAY16LE, AV_PIX_FMT_GRAY8,
      2, 4, 8, 4, SWS_BILINEAR, CPU_NATIVE, 1 },
    { "gray16 to gray8 c", AV_PIX_FMT_GRAY16LE, AV_PIX_FMT_GRAY8,
      2, 4, 8, 4, SWS_BILINEAR, CPU_MMX_ONLY, 1 },

    { "gray16 bicubic native", AV_PIX_FMT_GRAY16LE, AV_PIX_FMT_GRAY16LE,
      2, 4, 8, 4, SWS_BICUBIC, CPU_NATIVE, 1 },
    { "gray16 bicubic c", AV_PIX_FMT_GRAY16LE, AV_PIX_FMT_GRAY16LE,
      2, 4, 8, 4, SWS_BICUBIC, CPU_MMX_ONLY, 1 },

    { "yuv420p16 bicubic native", AV_PIX_FMT_YUV420P16LE, AV_PIX_FMT_YUV420P16LE,
      2, 2, 8, 4, SWS_BICUBIC, CPU_NATIVE, 1 },
    { "yuv420p16 bicubic c", AV_PIX_FMT_YUV420P16LE, AV_PIX_FMT_YUV420P16LE,
      2, 2, 8, 4, SWS_BICUBIC, CPU_MMX_ONLY, 1 },
};

/* Source plane ends on an unmapped page, so any load past the packed
 * plane faults. The destination is a normal padded buffer. */
static int scale_tight(const ScaleCase *c)
{
    const AVPixFmtDescriptor *desc = av_pix_fmt_desc_get(c->src_fmt);
    uint8_t *src[4] = { NULL, NULL, NULL, NULL };
    uint8_t *dst[4] = { NULL, NULL, NULL, NULL };
    int src_linesize[4] = { 0, 0, 0, 0 };
    int dst_linesize[4];
    struct SwsContext *ctx = NULL;
    long pagesz;
    int i, ret;

    if (!desc)
        return 2;
    pagesz = sysconf(_SC_PAGESIZE);
    if (pagesz < 1)
        return 2;

    if (av_image_fill_linesizes(src_linesize, c->src_fmt, c->src_w) < 0)
        return 2;

    for (i = 0; i < 4; i++) {
        int vshift = (i == 1 || i == 2) ? desc->log2_chroma_h : 0;
        int height = (c->src_h + (1 << vshift) - 1) >> vshift;
        size_t bytes;
        uint8_t *map;

        if (src_linesize[i] <= 0 || height <= 0)
            continue;
        bytes = (size_t)src_linesize[i] * (size_t)height;
        if (!bytes || bytes > (size_t)pagesz)
            return 2;
        map = mmap(NULL, (size_t)pagesz * 2, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (map == MAP_FAILED)
            return 2;
        if (mprotect(map + pagesz, (size_t)pagesz, PROT_NONE) != 0)
            return 2;
        src[i] = map + pagesz - bytes;
        memset(src[i], 0x5a, bytes);
    }

    if (av_image_alloc(dst, dst_linesize, c->dst_w, c->dst_h, c->dst_fmt, 32) < 0)
        return 2;

    if (c->cpu_mode == CPU_MMX_ONLY)
        av_force_cpu_flags(AV_CPU_FLAG_MMX);

    ctx = sws_getContext(c->src_w, c->src_h, c->src_fmt,
                         c->dst_w, c->dst_h, c->dst_fmt,
                         c->flags, NULL, NULL, NULL);
    if (!ctx) {
        av_freep(&dst[0]);
        return 3;
    }

    ret = sws_scale(ctx, (const uint8_t *const *)src, src_linesize,
                    0, c->src_h, dst, dst_linesize);
    sws_freeContext(ctx);
    av_freep(&dst[0]);
    return ret == c->dst_h ? 0 : 4;
}

static int scale_padded(const ScaleCase *c)
{
    uint8_t *src[4] = { NULL, NULL, NULL, NULL };
    uint8_t *dst[4] = { NULL, NULL, NULL, NULL };
    int src_linesize[4], dst_linesize[4];
    struct SwsContext *ctx;
    int ret;

    if (av_image_alloc(src, src_linesize, c->src_w, c->src_h, c->src_fmt, 32) < 0)
        return 2;
    if (av_image_alloc(dst, dst_linesize, c->dst_w, c->dst_h, c->dst_fmt, 32) < 0)
        return 2;
    memset(src[0], 0x5a, (size_t)src_linesize[0] * (size_t)c->src_h);

    ctx = sws_getContext(c->src_w, c->src_h, c->src_fmt,
                         c->dst_w, c->dst_h, c->dst_fmt,
                         c->flags, NULL, NULL, NULL);
    if (!ctx) {
        av_freep(&src[0]);
        av_freep(&dst[0]);
        return 3;
    }
    ret = sws_scale(ctx, (const uint8_t *const *)src, src_linesize,
                    0, c->src_h, dst, dst_linesize);
    sws_freeContext(ctx);
    av_freep(&src[0]);
    av_freep(&dst[0]);
    return ret == c->dst_h ? 0 : 4;
}

static int run_case(const ScaleCase *c)
{
    pid_t pid;
    int status;

    pid = fork();
    if (pid < 0) {
        fprintf(stderr, "%s: fork failed\n", c->name);
        return 1;
    }
    if (pid == 0) {
        int ret = c->tight ? scale_tight(c) : scale_padded(c);
        _exit(ret);
    }

    if (waitpid(pid, &status, 0) < 0) {
        fprintf(stderr, "%s: wait failed\n", c->name);
        return 1;
    }
    if (WIFSIGNALED(status)) {
        fprintf(stderr, "%s: read past the source plane (signal %d)\n",
                c->name, WTERMSIG(status));
        return 1;
    }
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        fprintf(stderr, "%s: scale failed (status %d)\n",
                c->name, WIFEXITED(status) ? WEXITSTATUS(status) : -1);
        return 1;
    }
    return 0;
}

int main(void)
{
    int failed = 0;
    size_t i;

    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        if (run_case(&cases[i]))
            failed++;
        else
            fprintf(stderr, "%s: ok\n", cases[i].name);
    }

    if (failed) {
        fprintf(stderr, "%d case(s) read past a tightly packed source plane\n",
                failed);
        return 1;
    }
    return 0;
}
