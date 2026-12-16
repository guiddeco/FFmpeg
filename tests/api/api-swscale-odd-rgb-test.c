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

/**
 * Odd-width packed RGB output must stay inside the buffer the caller
 * declared. sws_scale() is given a destination stride equal to the packed
 * row size. Bytes at and past height * stride belong to the caller and
 * must be unchanged when the call returns, including when the destination
 * width is odd and the converter stores pixels in pairs.
 *
 * RGB8, BGR8, RGB4, BGR4, RGB4_BYTE and BGR4_BYTE are not part of this
 * check: an odd width keeps full chroma interpolation for those formats,
 * so they do not use the paired low-bit writer.
 */

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <setjmp.h>

#include "libavutil/imgutils.h"
#include "libavutil/log.h"
#include "libavutil/pixdesc.h"
#include "libswscale/swscale.h"

#define GUARD_BYTES 4096
#define SRC_W 16
#define SRC_H 8

static sigjmp_buf overflow_env;
static volatile sig_atomic_t overflow_caught;

static void overflow_signal(int sig)
{
    (void)sig;
    overflow_caught = 1;
    siglongjmp(overflow_env, 1);
}

static int fill_yuv420(uint8_t *src[4], const int linesize[4], int w, int h)
{
    int y, chroma_h, chroma_w;

    for (y = 0; y < h; y++)
        memset(src[0] + y * linesize[0], 16 + (y * 13) % 200, w);

    chroma_h = (h + 1) / 2;
    chroma_w = (w + 1) / 2;
    for (y = 0; y < chroma_h; y++) {
        memset(src[1] + y * linesize[1], 64, chroma_w);
        memset(src[2] + y * linesize[2], 192, chroma_w);
    }
    return 0;
}

/**
 * Scale a crafted YUV420P frame into a tightly packed destination.
 * Returns 0 when the packed buffer is respected and a slice was produced.
 * Returns 1 when bytes past that buffer change, or the converter faults.
 */
static int scale_packed(const char *name, enum AVPixelFormat fmt,
                        int dst_w, int dst_h, int flags)
{
    struct SwsContext *sws = NULL;
    uint8_t *src[4] = { NULL };
    int src_linesize[4] = { 0 };
    uint8_t *dst_buf = NULL;
    uint8_t *guard_ref = NULL;
    uint8_t *dst_planes[4] = { NULL };
    int dst_linesize[4] = { 0 };
    int row_bytes, ret, failed = 0;
    size_t packed, i, spilled = 0, written = 0;
    struct sigaction action, previous;

    row_bytes = av_image_get_linesize(fmt, dst_w, 0);
    if (row_bytes <= 0) {
        fprintf(stderr, "FAIL %s: no packed linesize\n", name);
        return 1;
    }
    packed = (size_t)row_bytes * (size_t)dst_h;

    sws = sws_getContext(SRC_W, SRC_H, AV_PIX_FMT_YUV420P,
                         dst_w, dst_h, fmt, flags, NULL, NULL, NULL);
    if (!sws) {
        fprintf(stderr, "FAIL %s: sws_getContext rejected the conversion\n", name);
        return 1;
    }

    ret = av_image_alloc(src, src_linesize, SRC_W, SRC_H, AV_PIX_FMT_YUV420P, 32);
    if (ret < 0) {
        fprintf(stderr, "FAIL %s: source allocation failed\n", name);
        failed = 1;
        goto done;
    }
    fill_yuv420(src, src_linesize, SRC_W, SRC_H);

    if (posix_memalign((void **)&dst_buf, 64, packed + GUARD_BYTES)) {
        fprintf(stderr, "FAIL %s: destination allocation failed\n", name);
        failed = 1;
        goto done;
    }
    guard_ref = malloc(GUARD_BYTES);
    if (!guard_ref) {
        fprintf(stderr, "FAIL %s: guard allocation failed\n", name);
        failed = 1;
        goto done;
    }

    memset(dst_buf, 0x3C, packed);
    for (i = 0; i < GUARD_BYTES; i++)
        dst_buf[packed + i] = (uint8_t)(0xA5 ^ (i * 17));
    memcpy(guard_ref, dst_buf + packed, GUARD_BYTES);

    dst_planes[0] = dst_buf;
    dst_linesize[0] = row_bytes;

    memset(&action, 0, sizeof(action));
    action.sa_handler = overflow_signal;
    sigemptyset(&action.sa_mask);
    overflow_caught = 0;
    sigaction(SIGSEGV, &action, &previous);
    sigaction(SIGBUS, &action, NULL);

    if (sigsetjmp(overflow_env, 1) == 0) {
        ret = sws_scale(sws, (const uint8_t *const *)src, src_linesize,
                        0, SRC_H, dst_planes, dst_linesize);
    } else {
        ret = -1;
    }
    sigaction(SIGSEGV, &previous, NULL);
    sigaction(SIGBUS, &previous, NULL);

    if (overflow_caught) {
        fprintf(stderr, "FAIL %s: converter wrote past the packed %zux%d %s buffer and faulted\n",
                name, packed, 1, av_get_pix_fmt_name(fmt));
        failed = 1;
        goto done;
    }

    for (i = 0; i < GUARD_BYTES; i++) {
        if (dst_buf[packed + i] != guard_ref[i])
            spilled++;
    }
    for (i = 0; i < packed; i++) {
        if (dst_buf[i] != 0x3C)
            written++;
    }

    if (ret != dst_h || written == 0 || spilled != 0) {
        fprintf(stderr,
                "FAIL %s: %s %dx%d flags=0x%x stride=%d returned %d, wrote %zu of %zu bytes, spilled %zu past the buffer\n",
                name, av_get_pix_fmt_name(fmt), dst_w, dst_h, flags, row_bytes,
                ret, written, packed, spilled);
        failed = 1;
    } else {
        printf("ok   %s\n", name);
    }

done:
    av_freep(&src[0]);
    free(dst_buf);
    free(guard_ref);
    sws_freeContext(sws);
    return failed;
}

int main(void)
{
    static const struct {
        const char *name;
        enum AVPixelFormat fmt;
        int dst_w, dst_h;
        int flags;
    } cases[] = {
        /* Even width, multiple of the asm store width: stays in bounds. */
        { "control rgb565 even", AV_PIX_FMT_RGB565LE, 16, 2, SWS_BILINEAR },
        { "control rgb444 even", AV_PIX_FMT_RGB444LE, 16, 2, SWS_BILINEAR },
        { "control x2rgb10 even", AV_PIX_FMT_X2RGB10LE, 16, 2, SWS_BILINEAR },

        /* C paired stores. BITEXACT keeps the portable writer on x86. */
        { "rgb565le point", AV_PIX_FMT_RGB565LE, 9, 2, SWS_POINT | SWS_BITEXACT },
        { "rgb565le bilinear", AV_PIX_FMT_RGB565LE, 9, 2, SWS_BILINEAR | SWS_BITEXACT },
        { "rgb565le bicubic", AV_PIX_FMT_RGB565LE, 9, 2, SWS_BICUBIC | SWS_BITEXACT },
        { "rgb565be bilinear", AV_PIX_FMT_RGB565BE, 9, 2, SWS_BILINEAR | SWS_BITEXACT },
        { "bgr565le bilinear", AV_PIX_FMT_BGR565LE, 9, 2, SWS_BILINEAR | SWS_BITEXACT },
        { "bgr565be bilinear", AV_PIX_FMT_BGR565BE, 9, 2, SWS_BILINEAR | SWS_BITEXACT },

        { "rgb555le point", AV_PIX_FMT_RGB555LE, 9, 2, SWS_POINT | SWS_BITEXACT },
        { "rgb555le bilinear", AV_PIX_FMT_RGB555LE, 9, 2, SWS_BILINEAR | SWS_BITEXACT },
        { "rgb555le bicubic", AV_PIX_FMT_RGB555LE, 9, 2, SWS_BICUBIC | SWS_BITEXACT },
        { "rgb555be bilinear", AV_PIX_FMT_RGB555BE, 9, 2, SWS_BILINEAR | SWS_BITEXACT },
        { "bgr555le bilinear", AV_PIX_FMT_BGR555LE, 9, 2, SWS_BILINEAR | SWS_BITEXACT },
        { "bgr555be bilinear", AV_PIX_FMT_BGR555BE, 9, 2, SWS_BILINEAR | SWS_BITEXACT },

        { "rgb444le point", AV_PIX_FMT_RGB444LE, 9, 2, SWS_POINT },
        { "rgb444le bilinear", AV_PIX_FMT_RGB444LE, 9, 2, SWS_BILINEAR },
        { "rgb444le bicubic", AV_PIX_FMT_RGB444LE, 9, 2, SWS_BICUBIC },
        { "rgb444be bilinear", AV_PIX_FMT_RGB444BE, 9, 2, SWS_BILINEAR },
        { "bgr444le bilinear", AV_PIX_FMT_BGR444LE, 9, 2, SWS_BILINEAR },
        { "bgr444be bilinear", AV_PIX_FMT_BGR444BE, 9, 2, SWS_BILINEAR },

        { "x2rgb10le point", AV_PIX_FMT_X2RGB10LE, 9, 2, SWS_POINT },
        { "x2rgb10le bilinear", AV_PIX_FMT_X2RGB10LE, 9, 2, SWS_BILINEAR },
        { "x2rgb10le bicubic", AV_PIX_FMT_X2RGB10LE, 9, 2, SWS_BICUBIC },
        { "x2bgr10le bilinear", AV_PIX_FMT_X2BGR10LE, 9, 2, SWS_BILINEAR },
        { "x2rgb10le width7", AV_PIX_FMT_X2RGB10LE, 7, 2, SWS_BILINEAR },
        { "rgb565le width15", AV_PIX_FMT_RGB565LE, 15, 2, SWS_BILINEAR | SWS_BITEXACT },

        /*
         * Default flags. The scaler uses its C packed writer for the last
         * two rows, which is this overflow, so the destination is two rows.
         * Big-endian x2rgb10 / x2bgr10 are rejected by sws_getContext and
         * are not part of this check.
         */
        { "rgb565le default", AV_PIX_FMT_RGB565LE, 9, 2, SWS_BILINEAR },
        { "rgb555le default", AV_PIX_FMT_RGB555LE, 9, 2, SWS_BILINEAR },
        { "rgb565le default bicubic", AV_PIX_FMT_RGB565LE, 9, 2, SWS_BICUBIC },
        { "rgb555le default point", AV_PIX_FMT_RGB555LE, 9, 2, SWS_POINT },
        { "rgb444le fast bilinear", AV_PIX_FMT_RGB444LE, 9, 2, SWS_FAST_BILINEAR },
    };
    int failed = 0;
    size_t i;

    av_log_set_level(AV_LOG_ERROR);

    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        failed |= scale_packed(cases[i].name, cases[i].fmt,
                               cases[i].dst_w, cases[i].dst_h, cases[i].flags);
    }

    if (failed)
        fprintf(stderr, "odd-width packed RGB writes past the destination buffer\n");
    return failed ? 1 : 0;
}
