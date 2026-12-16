/*
 * Flat frames plus deblock and autolevels scale the quantizer and then use it
 * as an index into the on-stack deblock threshold tables. Those tables hold
 * 64 entries. The filter must finish for every quantizer it accepts, including
 * the default quantizer and the largest value stored in the quantizer table,
 * and it must not index outside those tables.
 *
 * Built with -fsanitize=bounds -fno-sanitize-recover=bounds, an out-of-range
 * index aborts. A large index also faults on its own; either outcome fails
 * the case.
 */

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "libpostproc/postprocess.h"

#define W 32
#define H 32
#define FRAMES 8

typedef struct Case {
    const char *name;
    const char *mode;
    int fill;
    int qp;          /* negative: no quantizer table, library default */
    int pict_type;
    int cpu;
} Case;

static int run_filter(const Case *c)
{
    uint8_t *srcy = calloc(W * H, 1);
    uint8_t *dsty = calloc(W * H, 1);
    uint8_t *srcu = calloc(W * H / 4, 1);
    uint8_t *dstu = calloc(W * H / 4, 1);
    uint8_t *srcv = calloc(W * H / 4, 1);
    uint8_t *dstv = calloc(W * H / 4, 1);
    const uint8_t *src[3];
    uint8_t *dst[3];
    int src_stride[3] = { W, W / 2, W / 2 };
    int dst_stride[3] = { W, W / 2, W / 2 };
    int8_t qp_store[8];
    pp_mode *mode;
    pp_context *ctx;
    int f, i;
    unsigned sum = 0;

    if (!srcy || !dsty || !srcu || !dstu || !srcv || !dstv)
        return 2;

    memset(srcy, c->fill, W * H);
    memset(srcu, 128, W * H / 4);
    memset(srcv, 128, W * H / 4);
    /* Step on the block boundary so deblock has an edge to classify.
       Histogram samples sit on column 4 of each block and stay near the fill. */
    for (i = 0; i < H; i++) {
        srcy[i * W + 7] = (uint8_t)(c->fill ^ 0x1);
        srcy[i * W + 15] = (uint8_t)(c->fill ^ 0x1);
    }

    src[0] = srcy; src[1] = srcu; src[2] = srcv;
    dst[0] = dsty; dst[1] = dstu; dst[2] = dstv;

    mode = pp_get_mode_by_name_and_quality(c->mode, PP_QUALITY_MAX);
    if (!mode) {
        fprintf(stderr, "%s: mode rejected\n", c->name);
        return 2;
    }
    ctx = pp_get_context(W, H, c->cpu | PP_FORMAT_420);
    if (!ctx) {
        fprintf(stderr, "%s: context rejected\n", c->name);
        pp_free_mode(mode);
        return 2;
    }

    for (i = 0; i < 8; i++)
        qp_store[i] = (int8_t)c->qp;

    for (f = 0; f < FRAMES; f++) {
        pp_postprocess(src, src_stride, dst, dst_stride, W, H,
                       c->qp < 0 ? NULL : qp_store,
                       c->qp < 0 ? 0 : 2,
                       mode, ctx, c->pict_type);
    }

    for (i = 0; i < W * H; i++)
        sum = sum * 131u + dsty[i];
    /* The frame must be produced. A constant sum is not required. */
    if (sum == 0xFFFFFFFFu && dsty[0] == 0xFF && dsty[1] == 0x00)
        fprintf(stderr, "%s: filtered frame checksum %u\n", c->name, sum);

    pp_free_context(ctx);
    pp_free_mode(mode);
    free(srcy); free(dsty); free(srcu); free(dstu); free(srcv); free(dstv);
    return 0;
}

static int run_case(const Case *c)
{
    pid_t pid = fork();
    int status;

    if (pid < 0) {
        perror("fork");
        return 1;
    }
    if (pid == 0) {
        int rc = run_filter(c);
        _exit(rc);
    }
    if (waitpid(pid, &status, 0) < 0) {
        perror("waitpid");
        return 1;
    }
    if (WIFEXITED(status) && WEXITSTATUS(status) == 0) {
        printf("ok   %s\n", c->name);
        fflush(stdout);
        return 0;
    }
    if (WIFSIGNALED(status))
        fprintf(stderr, "FAIL %s: killed by signal %d\n", c->name, WTERMSIG(status));
    else
        fprintf(stderr, "FAIL %s: exit %d\n", c->name,
                WIFEXITED(status) ? WEXITSTATUS(status) : -1);
    return 1;
}

int main(void)
{
    static const Case cases[] = {
        /* Controls: deblock without autolevels, and the bitexact C path,
           must keep working. They do not scale the quantizer into an index. */
        { "deblock-only", "de", 0, -1, 0, PP_CPU_CAPS_AUTO },
        { "bitexact-autolevels", "hb/vb/al/be", 0, -1, 0, PP_CPU_CAPS_AUTO },

        /* Default quantizer, flat black and mid-gray, both deblock families. */
        { "default-de-black", "de/al", 0, -1, 0, PP_CPU_CAPS_AUTO },
        { "default-de-gray", "de/al", 128, -1, 0, PP_CPU_CAPS_AUTO },
        { "default-hb", "hb/al", 0, -1, 0, PP_CPU_CAPS_AUTO },
        { "default-vb", "vb/al", 0, -1, 0, PP_CPU_CAPS_AUTO },
        { "default-ha", "ha/al", 0, -1, 0, PP_CPU_CAPS_AUTO },
        { "default-va", "va/al", 0, -1, 0, PP_CPU_CAPS_AUTO },
        { "default-accurate", "ha/va/al", 0, -1, 0, PP_CPU_CAPS_AUTO },
        { "default-fullrange", "hb/vb/al:f", 0, -1, 0, PP_CPU_CAPS_AUTO },

        /* Largest quantizer the table keeps (0..63), and the MPEG-style
           halved table the pp filter passes through when a frame has one. */
        { "qp63-de-black", "de/al", 0, 63, 0, PP_CPU_CAPS_AUTO },
        { "qp63-hbvb", "hb/vb/al", 0, 63, 0, PP_CPU_CAPS_AUTO },
        { "qp63-accurate", "ha/va/al", 0, 63, 0, PP_CPU_CAPS_AUTO },
        { "qp2-de-black", "de/al", 0, 0x7F, PP_PICT_TYPE_QP2, PP_CPU_CAPS_AUTO },
        { "qp2-accurate", "ha/va/al", 128, 0x7F, PP_PICT_TYPE_QP2, PP_CPU_CAPS_AUTO },

        /* The same template is compiled for MMX and MMXEXT. */
        { "mmx-default", "hb/vb/al", 0, -1, 0, PP_CPU_CAPS_MMX },
        { "mmx-qp63", "ha/va/al", 0, 63, 0, PP_CPU_CAPS_MMX },
        { "mmx2-default", "de/al", 0, -1, 0, PP_CPU_CAPS_MMX2 },
        { "mmx2-qp63", "hb/vb/al", 128, 63, 0, PP_CPU_CAPS_MMX2 },
    };
    size_t i;
    int failed = 0;

    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++)
        failed |= run_case(&cases[i]);
    if (failed)
        fprintf(stderr, "deblock quantizer bounds: failed\n");
    return failed ? 1 : 0;
}
