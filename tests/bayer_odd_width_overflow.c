/*
 * Odd-width Bayer conversion must not read or write outside a tightly
 * packed frame. sws_scale() is the public entry point used by the raw
 * Bayer path: each 2x2 block steps by two columns, so an odd width has
 * to be rejected or emitted from samples that actually exist.
 *
 * Rows are placed so the first byte past the packed row (and, in the
 * contiguous layout, the first byte past the whole frame) is unmapped.
 * A conversion that stays inside the frame exits 0. A conversion that
 * steps outside dies on that guard. Even widths must still convert.
 *
 * Build and run (from a configured tree):
 *   make -j$(nproc) libswscale/libswscale.a libavutil/libavutil.a
 *   clang -g -O1 -I. -o tests/bayer_odd_width_overflow tests/bayer_odd_width_overflow.c \
 *       libswscale/libswscale.a libavutil/libavutil.a -lm -lpthread
 *   ./tests/bayer_odd_width_overflow
 */

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#include "libavutil/imgutils.h"
#include "libavutil/pixdesc.h"
#include "libswscale/swscale.h"

#define MAX_H 8

static long page_size;

struct plane {
    uint8_t *base;
    size_t map_len;
    uint8_t *data;
    int stride;
};

static int map_guarded(struct plane *p, int stride, int height, int row_bytes,
                       int contiguous)
{
    int y;
    size_t span;

    if (height < 1 || height > MAX_H || row_bytes < 1 || row_bytes >= page_size)
        return -1;

    if (contiguous) {
        span = (size_t)height * (size_t)row_bytes;
        if (span >= (size_t)page_size)
            return -1;
        p->stride = row_bytes;
        p->map_len = (size_t)page_size * 2;
        p->base = mmap(NULL, p->map_len, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (p->base == MAP_FAILED)
            return -1;
        if (mprotect(p->base + page_size, (size_t)page_size, PROT_NONE) != 0)
            return -1;
        p->data = p->base + page_size - span;
        for (y = 0; y < height; y++)
            memset(p->data + (size_t)y * (size_t)row_bytes, 0x3C + y, (size_t)row_bytes);
        return 0;
    }

    /* Each packed row ends on a page boundary. The following page is unmapped,
     * so a 2x2 block that touches column "width" faults on every row, not only
     * the last one. Stride is the distance between those row starts. */
    p->stride = (int)(page_size * 2);
    if (stride != 0 && p->stride < stride)
        return -1;
    p->map_len = (size_t)(height + 1) * (size_t)p->stride;
    p->base = mmap(NULL, p->map_len, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p->base == MAP_FAILED)
        return -1;
    for (y = 0; y < height; y++) {
        uint8_t *slot = p->base + (size_t)y * (size_t)p->stride;
        if (mprotect(slot + page_size, (size_t)page_size, PROT_NONE) != 0)
            return -1;
        memset(slot + page_size - row_bytes, 0x3C + y, (size_t)row_bytes);
    }
    p->data = p->base + page_size - row_bytes;
    return 0;
}

static int plane_height(const AVPixFmtDescriptor *desc, int height, int plane)
{
    int shift = (plane == 1 || plane == 2) ? desc->log2_chroma_h : 0;
    return (height + (1 << shift) - 1) >> shift;
}

static int run_case(enum AVPixelFormat src_fmt, enum AVPixelFormat dst_fmt,
                    int width, int height, int contiguous, int even)
{
    const AVPixFmtDescriptor *src_desc = av_pix_fmt_desc_get(src_fmt);
    const AVPixFmtDescriptor *dst_desc = av_pix_fmt_desc_get(dst_fmt);
    struct SwsContext *sws;
    struct plane src_planes[4], dst_planes[4];
    const uint8_t *src_data[4] = { NULL, NULL, NULL, NULL };
    uint8_t *dst_data[4] = { NULL, NULL, NULL, NULL };
    int src_stride[4] = { 0, 0, 0, 0 };
    int dst_stride[4] = { 0, 0, 0, 0 };
    int src_lines[4], dst_lines[4];
    int i, ret, planes;

    memset(src_planes, 0, sizeof(src_planes));
    memset(dst_planes, 0, sizeof(dst_planes));

    if (!src_desc || !dst_desc)
        return 2;
    if (av_image_fill_linesizes(src_lines, src_fmt, width) < 0)
        return 2;
    if (av_image_fill_linesizes(dst_lines, dst_fmt, width) < 0)
        return 2;

    for (i = 0; i < 4; i++) {
        if (!src_lines[i])
            continue;
        if (map_guarded(&src_planes[i], 0,
                        plane_height(src_desc, height, i),
                        src_lines[i], contiguous) < 0)
            return 2;
        src_data[i] = src_planes[i].data;
        src_stride[i] = src_planes[i].stride;
    }
    for (i = 0; i < 4; i++) {
        if (!dst_lines[i])
            continue;
        if (map_guarded(&dst_planes[i], 0,
                        plane_height(dst_desc, height, i),
                        dst_lines[i], contiguous) < 0)
            return 2;
        dst_data[i] = dst_planes[i].data;
        dst_stride[i] = dst_planes[i].stride;
    }

    /* Bayer descriptors list three components on plane 0; sws_scale rejects
     * a null plane pointer for every component slot. Mirror plane 0. */
    planes = 0;
    for (i = 0; i < 4; i++)
        if (src_desc->comp[i].depth)
            planes = i + 1;
    for (i = 0; i < planes; i++) {
        int plane = src_desc->comp[i].plane;
        src_data[plane] = src_planes[plane].data;
        src_stride[plane] = src_planes[plane].stride;
    }

    sws = sws_getContext(width, height, src_fmt, width, height, dst_fmt,
                         SWS_BILINEAR, NULL, NULL, NULL);
    if (!sws)
        return even ? 4 : 0;

    ret = sws_scale(sws, src_data, src_stride, 0, height, dst_data, dst_stride);
    sws_freeContext(sws);

    if (even)
        return ret == height ? 0 : 5;
    /* Odd width: either the conversion is refused or it finishes inside
     * the packed frame. Leaving the frame is a signal, not a return code. */
    if (ret < 0 || ret == height)
        return 0;
    return 6;
}

struct geom {
    int width;
    int height;
    int even;
    const char *name;
};

int main(void)
{
    static const enum AVPixelFormat src_fmts[] = {
        AV_PIX_FMT_BAYER_BGGR8,
        AV_PIX_FMT_BAYER_BGGR16LE,
        AV_PIX_FMT_BAYER_BGGR16BE,
        AV_PIX_FMT_BAYER_RGGB8,
        AV_PIX_FMT_BAYER_RGGB16LE,
        AV_PIX_FMT_BAYER_RGGB16BE,
        AV_PIX_FMT_BAYER_GBRG8,
        AV_PIX_FMT_BAYER_GBRG16LE,
        AV_PIX_FMT_BAYER_GBRG16BE,
        AV_PIX_FMT_BAYER_GRBG8,
        AV_PIX_FMT_BAYER_GRBG16LE,
        AV_PIX_FMT_BAYER_GRBG16BE,
    };
    static const enum AVPixelFormat dst_fmts[] = {
        AV_PIX_FMT_RGB24,
        AV_PIX_FMT_RGB48,
        AV_PIX_FMT_YUV420P,
    };
    static const struct geom geoms[] = {
        { 5, 2, 0, "odd-copy" },
        { 5, 6, 0, "odd-interpolate" },
        { 5, 3, 0, "odd-height" },
        { 1, 2, 0, "width-1" },
        { 4, 2, 1, "even-copy" },
        { 4, 6, 1, "even-interpolate" },
        { 4, 3, 1, "even-height" },
    };
    static const int layouts[] = { 1, 0 }; /* contiguous, then per-row */
    int failures = 0;
    int ran = 0;
    size_t s, d, g, L;

    page_size = sysconf(_SC_PAGESIZE);
    if (page_size < 4096) {
        fprintf(stderr, "unexpected page size %ld\n", page_size);
        return 2;
    }

    for (s = 0; s < sizeof(src_fmts) / sizeof(src_fmts[0]); s++) {
        for (d = 0; d < sizeof(dst_fmts) / sizeof(dst_fmts[0]); d++) {
            for (g = 0; g < sizeof(geoms) / sizeof(geoms[0]); g++) {
                for (L = 0; L < sizeof(layouts) / sizeof(layouts[0]); L++) {
                    pid_t pid;
                    int status;
                    const char *layout = layouts[L] ? "contiguous" : "per-row";

                    ran++;
                    pid = fork();
                    if (pid < 0) {
                        perror("fork");
                        return 2;
                    }
                    if (pid == 0) {
                        int code = run_case(src_fmts[s], dst_fmts[d],
                                            geoms[g].width, geoms[g].height,
                                            layouts[L], geoms[g].even);
                        _exit(code);
                    }
                    if (waitpid(pid, &status, 0) < 0) {
                        perror("waitpid");
                        return 2;
                    }
                    if (WIFSIGNALED(status) || !WIFEXITED(status) ||
                        WEXITSTATUS(status) != 0) {
                        failures++;
                        fprintf(stderr,
                                "FAIL %s %s %dx%d %s -> %s (%s)\n",
                                geoms[g].name, layout,
                                geoms[g].width, geoms[g].height,
                                av_get_pix_fmt_name(src_fmts[s]),
                                av_get_pix_fmt_name(dst_fmts[d]),
                                WIFSIGNALED(status) ? strsignal(WTERMSIG(status))
                                                    : "exit");
                    }
                }
            }
        }
    }

    if (failures) {
        fprintf(stderr, "%d/%d Bayer conversions accessed outside a packed frame\n",
                failures, ran);
        return 1;
    }
    printf("all %d Bayer conversions stayed inside the packed frame\n", ran);
    return 0;
}
