/*
 * Odd-width packed 4:2:2 to planar conversion must stay inside the
 * destination planes sized to the minimum linesize.
 *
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

#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "libavutil/cpu.h"
#include "libavutil/imgutils.h"
#include "libavutil/mem.h"
#include "libavutil/pixdesc.h"
#include "libswscale/rgb2rgb.h"
#include "libswscale/swscale.h"

#define REDZONE 64
#define POISON  0xA5

void ff_uyvytoyuv422_sse2(uint8_t *ydst, uint8_t *udst, uint8_t *vdst,
                          const uint8_t *src, int width, int height,
                          int lumStride, int chromStride, int srcStride);
void ff_uyvytoyuv422_avx(uint8_t *ydst, uint8_t *udst, uint8_t *vdst,
                         const uint8_t *src, int width, int height,
                         int lumStride, int chromStride, int srcStride);

typedef struct {
    uint8_t *base;
    uint8_t *data;
    int linesize;
    size_t bytes;
} Plane;

static const char *converter_name(void)
{
    if (uyvytoyuv422 == ff_uyvytoyuv422_sse2)
        return "sse2";
    if (uyvytoyuv422 == ff_uyvytoyuv422_avx)
        return "avx";
    return "other";
}

static int alloc_plane(Plane *p, int linesize, int height)
{
    size_t bytes;

    memset(p, 0, sizeof(*p));
    if (linesize <= 0 || height <= 0)
        return 0;

    bytes = (size_t)linesize * (size_t)height;
    p->base = av_malloc(bytes + 2 * REDZONE);
    if (!p->base)
        return AVERROR(ENOMEM);

    memset(p->base, POISON, bytes + 2 * REDZONE);
    p->data = p->base + REDZONE;
    memset(p->data, 0x3C, bytes);
    p->linesize = linesize;
    p->bytes = bytes;
    return 0;
}

static void free_plane(Plane *p)
{
    av_freep(&p->base);
    p->data = NULL;
}

/* Bytes outside the plane-sized region must be unchanged. */
static int redzone_touched(const Plane *p, int *where, int *count)
{
    int i, n = 0, first = 0;

    if (!p->base)
        return 0;

    for (i = 0; i < REDZONE; i++) {
        if (p->base[i] != POISON) {
            if (!n)
                first = i - REDZONE;
            n++;
        }
        if (p->data[p->bytes + i] != POISON) {
            if (!n)
                first = (int)p->bytes + i;
            n++;
        }
    }
    if (where)
        *where = first;
    if (count)
        *count = n;
    return n;
}

static int plane_height(const AVPixFmtDescriptor *desc, int plane, int height)
{
    int shift = (plane == 1 || plane == 2) ? desc->log2_chroma_h : 0;
    return (height + (1 << shift) - 1) >> shift;
}

/*
 * Luma samples and chroma samples that belong to a complete pixel pair must
 * match the packed source. The trailing chroma sample of an odd width is not
 * checked: a converter may store it or leave it, as long as it stays inside
 * the chroma plane.
 */
static int samples_match(enum AVPixelFormat src_fmt, enum AVPixelFormat dst_fmt,
                         int width, int height,
                         const uint8_t *src, int src_stride,
                         const Plane *y, const Plane *u, const Plane *v,
                         char *err, size_t err_len)
{
    const int pairs = width / 2;
    const int y_off = src_fmt == AV_PIX_FMT_UYVY422 ? 1 : 0;
    const int u_off = src_fmt == AV_PIX_FMT_UYVY422 ? 0 : 1;
    int row, x;

    if (dst_fmt != AV_PIX_FMT_YUV422P && dst_fmt != AV_PIX_FMT_YUV420P)
        return 0;

    for (row = 0; row < height; row++) {
        const uint8_t *srow = src + (size_t)row * src_stride;
        for (x = 0; x < width; x++) {
            uint8_t expect = srow[2 * x + y_off];
            uint8_t got = y->data[(size_t)row * y->linesize + x];
            if (got != expect) {
                snprintf(err, err_len,
                         "luma[%d,%d]=0x%02x expected 0x%02x",
                         x, row, got, expect);
                return 1;
            }
        }
        if (dst_fmt != AV_PIX_FMT_YUV422P)
            continue;
        for (x = 0; x < pairs; x++) {
            uint8_t eu = srow[4 * x + u_off];
            uint8_t ev = srow[4 * x + u_off + 2];
            uint8_t gu = u->data[(size_t)row * u->linesize + x];
            uint8_t gv = v->data[(size_t)row * v->linesize + x];
            if (gu != eu || gv != ev) {
                snprintf(err, err_len,
                         "chroma[%d,%d] U/V=0x%02x/0x%02x expected 0x%02x/0x%02x",
                         x, row, gu, gv, eu, ev);
                return 1;
            }
        }
    }
    return 0;
}

static int check_conversion(const char *cpu_name,
                            enum AVPixelFormat src_fmt,
                            enum AVPixelFormat dst_fmt,
                            int width, int height)
{
    const AVPixFmtDescriptor *desc = av_pix_fmt_desc_get(dst_fmt);
    uint8_t *src_data[4] = { NULL };
    int src_linesize[4] = { 0 };
    Plane dst[3];
    uint8_t *dst_data[4];
    int dst_linesize[4];
    struct SwsContext *sws = NULL;
    int i, ret, got, failed = 0;
    char err[128];

    memset(dst, 0, sizeof(dst));
    ret = av_image_alloc(src_data, src_linesize, width, height, src_fmt, 32);
    if (ret < 0) {
        fprintf(stderr, "FAIL %s %s->%s %dx%d: source alloc %d\n",
                cpu_name, av_get_pix_fmt_name(src_fmt),
                av_get_pix_fmt_name(dst_fmt), width, height, ret);
        return 1;
    }
    for (i = 0; i < height; i++) {
        int x;
        for (x = 0; x < src_linesize[0]; x++)
            src_data[0][i * src_linesize[0] + x] =
                (uint8_t)(x * 17 + i * 131 + 9);
    }

    for (i = 0; i < 3; i++) {
        int ls = av_image_get_linesize(dst_fmt, width, i);
        int ph;
        if (ls < 0) {
            fprintf(stderr, "FAIL %s %s->%s %dx%d: linesize plane %d\n",
                    cpu_name, av_get_pix_fmt_name(src_fmt),
                    av_get_pix_fmt_name(dst_fmt), width, height, i);
            failed = 1;
            goto done;
        }
        ph = ls ? plane_height(desc, i, height) : 0;
        if (alloc_plane(&dst[i], ls, ph) < 0) {
            fprintf(stderr, "FAIL %s %s->%s %dx%d: dest alloc\n",
                    cpu_name, av_get_pix_fmt_name(src_fmt),
                    av_get_pix_fmt_name(dst_fmt), width, height);
            failed = 1;
            goto done;
        }
    }

    sws = sws_getContext(width, height, src_fmt, width, height, dst_fmt,
                         SWS_BILINEAR, NULL, NULL, NULL);
    if (!sws) {
        fprintf(stderr, "FAIL %s %s->%s %dx%d: sws_getContext\n",
                cpu_name, av_get_pix_fmt_name(src_fmt),
                av_get_pix_fmt_name(dst_fmt), width, height);
        failed = 1;
        goto done;
    }

    for (i = 0; i < 4; i++) {
        dst_data[i] = i < 3 ? dst[i].data : NULL;
        dst_linesize[i] = i < 3 ? dst[i].linesize : 0;
    }

    got = sws_scale(sws, (const uint8_t *const *)src_data, src_linesize,
                    0, height, dst_data, dst_linesize);
    if (got != height) {
        fprintf(stderr, "FAIL %s %s->%s %dx%d: sws_scale returned %d (converter %s)\n",
                cpu_name, av_get_pix_fmt_name(src_fmt),
                av_get_pix_fmt_name(dst_fmt), width, height, got,
                converter_name());
        failed = 1;
        goto done;
    }

    for (i = 0; i < 3; i++) {
        int where = 0, count = 0;
        static const char *plane_name[] = { "Y", "U", "V" };
        if (redzone_touched(&dst[i], &where, &count)) {
            fprintf(stderr,
                    "FAIL %s %s->%s %dx%d: wrote %d byte(s) outside %s plane "
                    "(first offset %d, linesize %d, converter %s)\n",
                    cpu_name, av_get_pix_fmt_name(src_fmt),
                    av_get_pix_fmt_name(dst_fmt), width, height,
                    count, plane_name[i], where, dst[i].linesize,
                    converter_name());
            failed = 1;
        }
    }

    if (samples_match(src_fmt, dst_fmt, width, height,
                      src_data[0], src_linesize[0],
                      &dst[0], &dst[1], &dst[2], err, sizeof(err))) {
        fprintf(stderr, "FAIL %s %s->%s %dx%d: %s (converter %s)\n",
                cpu_name, av_get_pix_fmt_name(src_fmt),
                av_get_pix_fmt_name(dst_fmt), width, height, err,
                converter_name());
        failed = 1;
    }

done:
    sws_freeContext(sws);
    av_freep(&src_data[0]);
    for (i = 0; i < 3; i++)
        free_plane(&dst[i]);
    return failed;
}

static int run_suite(const char *cpu_name)
{
    static const int widths[] = { 1, 2, 15, 16, 31, 32, 33, 63, 64, 65, 95 };
    static const int heights[] = { 1, 2 };
    static const enum AVPixelFormat src_fmts[] = {
        AV_PIX_FMT_UYVY422, AV_PIX_FMT_YUYV422
    };
    static const enum AVPixelFormat dst_fmts[] = {
        AV_PIX_FMT_YUV422P, AV_PIX_FMT_YUV420P
    };
    int wi, hi, si, di, failed = 0;

    for (si = 0; si < (int)(sizeof(src_fmts) / sizeof(src_fmts[0])); si++) {
        for (di = 0; di < (int)(sizeof(dst_fmts) / sizeof(dst_fmts[0])); di++) {
            for (wi = 0; wi < (int)(sizeof(widths) / sizeof(widths[0])); wi++) {
                for (hi = 0; hi < (int)(sizeof(heights) / sizeof(heights[0])); hi++) {
                    failed += check_conversion(cpu_name, src_fmts[si], dst_fmts[di],
                                               widths[wi], heights[hi]);
                }
            }
        }
    }
    /* Name is meaningful only after sws init. Print it once more. */
    fprintf(stderr, "cpu %s uyvytoyuv422=%s failures=%d\n",
            cpu_name, converter_name(), failed);
    return failed ? 1 : 0;
}

int main(void)
{
    const int hw = av_get_cpu_flags();
    int sse2_flags, avx_flags, nmodes = 0, i, status = 0;
    struct {
        int flags;
        const char *name;
        pid_t pid;
    } modes[2];

    if (!(hw & AV_CPU_FLAG_SSE2)) {
        fprintf(stderr, "FAIL: SSE2 is required to exercise the x86 converter\n");
        return 1;
    }

    sse2_flags = hw & ~(AV_CPU_FLAG_AVX | AV_CPU_FLAG_AVXSLOW |
                        AV_CPU_FLAG_AVX2 | AV_CPU_FLAG_AVX512 |
                        AV_CPU_FLAG_FMA3 | AV_CPU_FLAG_FMA4 |
                        AV_CPU_FLAG_XOP);
    sse2_flags |= AV_CPU_FLAG_SSE2 | AV_CPU_FLAG_MMX;
    modes[nmodes].flags = sse2_flags;
    modes[nmodes].name = "sse2";
    nmodes++;

    if (hw & AV_CPU_FLAG_AVX) {
        avx_flags = sse2_flags | AV_CPU_FLAG_AVX | (hw & AV_CPU_FLAG_AVXSLOW);
        modes[nmodes].flags = avx_flags;
        modes[nmodes].name = "avx";
        nmodes++;
    }

    for (i = 0; i < nmodes; i++) {
        pid_t pid = fork();
        if (pid < 0) {
            perror("fork");
            return 1;
        }
        if (pid == 0) {
            av_force_cpu_flags(modes[i].flags);
            _exit(run_suite(modes[i].name) ? 1 : 0);
        }
        modes[i].pid = pid;
    }

    for (i = 0; i < nmodes; i++) {
        int wstatus = 0;
        if (waitpid(modes[i].pid, &wstatus, 0) < 0) {
            perror("waitpid");
            return 1;
        }
        if (!WIFEXITED(wstatus) || WEXITSTATUS(wstatus) != 0) {
            fprintf(stderr, "FAIL: %s mode exited %s status %d\n",
                    modes[i].name,
                    WIFSIGNALED(wstatus) ? "on signal" : "with",
                    WIFSIGNALED(wstatus) ? WTERMSIG(wstatus) : WEXITSTATUS(wstatus));
            status = 1;
        }
    }
    return status;
}
