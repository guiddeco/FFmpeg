/*
 * HE-AAC SBR noise must not store past the QMF work buffer.
 *
 * An odd high-frequency band count that ends on QMF bin 64 is accepted by the
 * SBR header check. The AArch64 NEON noise routines (and the x86 SSE2 routines)
 * apply noise two or four bands at a time and keep going while a remainder is
 * left, so the last store includes one complex sample past that bin. On the
 * last time slot of the second QMF half, those eight bytes are the start of
 * the gain-smoothing array that follows the work buffer in the channel state.
 */

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "libavutil/mem.h"

#include "libavcodec/aac.h"
#include "libavcodec/avcodec.h"
#include "libavcodec/put_bits.h"
#include "libavcodec/sbrdsp.h"

#define CANARY 0xA5A5A5A5u
#define TAIL_WORDS 16

static void put(PutBitContext *pb, unsigned value, int bits)
{
    put_bits(pb, bits, value);
}

/* AudioSpecificConfig: explicit SBR, core AAC-LC at 16 kHz, output 32 kHz, mono. */
static int write_asc(PutBitContext *pb)
{
    put(pb, 5, 5); /* SBR */
    put(pb, 8, 4); /* 16000 Hz core */
    put(pb, 1, 4); /* mono */
    put(pb, 5, 4); /* 32000 Hz output */
    put(pb, 2, 5); /* AAC-LC */
    put(pb, 0, 1); /* frameLengthFlag */
    put(pb, 0, 1); /* dependsOnCoreCoder */
    put(pb, 0, 1); /* extensionFlag */
    return 0;
}

/*
 * SBR payload after the 4-bit extension id.
 * bs_stop_freq selects k2 == 64. bs_start_freq 4 yields kx == 17 and M == 47;
 * bs_start_freq 8 yields kx == 21 and M == 43. Both sums are 64 and both band
 * counts are odd. FIXVAR places the trailing time border at 19 (QMF row 37).
 * Smoothing is off, so each g_temp row is the gain vector for that slot.
 */
static void write_sbr_payload(PutBitContext *pb, int header, int start_freq)
{
    int j;

    put(pb, header, 1); /* bs_header_flag */
    if (header) {
        put(pb, 0, 1);          /* bs_amp_res: 1.5 dB */
        put(pb, start_freq, 4); /* bs_start_freq */
        put(pb, 13, 4);         /* bs_stop_freq -> k2 = 64 */
        put(pb, 1, 3);          /* bs_xover_band */
        put(pb, 0, 2);          /* bs_reserved */
        put(pb, 1, 1);          /* bs_header_extra_1 */
        put(pb, 1, 1);          /* bs_header_extra_2 */
        put(pb, 0, 2);          /* bs_freq_scale: linear, one bin per master band */
        put(pb, 0, 1);          /* bs_alter_scale */
        put(pb, 0, 2);          /* bs_noise_bands -> one noise band */
        put(pb, 0, 2);          /* bs_limiter_bands */
        put(pb, 2, 2);          /* bs_limiter_gains */
        put(pb, 1, 1);          /* bs_interpol_freq */
        put(pb, 1, 1);          /* bs_smoothing_mode: smoothing off */
    }

    put(pb, 0, 1);  /* bs_data_extra */
    put(pb, 1, 2);  /* FIXVAR */
    put(pb, 3, 2);  /* abs_bord_trail = 16 + 3 = 19 */
    put(pb, 0, 2);  /* num_rel_trail */
    put(pb, 0, 1);  /* bs_pointer: no sinusoid-only envelope */
    put(pb, 0, 1);  /* low frequency resolution */
    put(pb, 0, 1);  /* bs_df_env */
    put(pb, 0, 1);  /* bs_df_noise */
    put(pb, 0, 2);  /* bs_invf_mode */

    put(pb, 64, 7); /* envelope start value */
    for (j = 0; j < 23; j++)
        put(pb, 0, 2); /* frequency-delta Huffman symbol for +0 */

    put(pb, 15, 5); /* noise floor */
    put(pb, 0, 1);  /* bs_add_harmonic_flag */
    put(pb, 0, 1);  /* bs_extended_data */
}

/* FIL length is in bytes. Leave slack after the SBR bits so the byte-count check passes. */
static int build_frame(uint8_t *dst, int dst_size, int *out_size,
                        int header, int start_freq)
{
    PutBitContext pb;
    uint8_t sbr[64];
    PutBitContext sbr_pb;
    int sbr_bits, sbr_bytes, i;
    const int fil_bytes = 32;

    memset(sbr, 0, sizeof(sbr));
    init_put_bits(&sbr_pb, sbr, sizeof(sbr));
    put(&sbr_pb, 0xd, 4);
    write_sbr_payload(&sbr_pb, header, start_freq);
    flush_put_bits(&sbr_pb);
    sbr_bits = put_bits_count(&sbr_pb);
    if (sbr_bits > 14 * 8)
        return -1;

    init_put_bits(&pb, dst, dst_size);
    put(&pb, 0, 3);
    put(&pb, 0, 4);
    put(&pb, 0, 8);
    put(&pb, 0, 1);
    put(&pb, 0, 2);
    put(&pb, 0, 1);
    put(&pb, 0, 6);
    put(&pb, 0, 1);
    put(&pb, 0, 1);
    put(&pb, 0, 1);
    put(&pb, 0, 1);

    put(&pb, 6, 3);
    put(&pb, 15, 4);
    put(&pb, fil_bytes - 14, 8); /* escaped count: 15 + n - 1 == fil_bytes */
    for (i = 0; i < fil_bytes * 8; i++) {
        int bit = 0;
        if (i < sbr_bits)
            bit = (sbr[i >> 3] >> (7 - (i & 7))) & 1;
        put(&pb, bit, 1);
    }
    put(&pb, 7, 3);
    flush_put_bits(&pb);
    sbr_bytes = put_bits_count(&pb) / 8;
    if (sbr_bytes <= 0 || sbr_bytes > dst_size)
        return -1;
    *out_size = sbr_bytes;
    return 0;
}

static int canary_unchanged(const uint32_t *tail)
{
    int i;
    for (i = 0; i < TAIL_WORDS; i++)
        if (tail[i] != CANARY)
            return 0;
    return 1;
}

/* Every noise routine the decoder installs must stop at the requested bands. */
static int test_noise_functions(void)
{
    SBRDSPContext dsp;
    int fn, failed = 0;
    static const int odd_counts[] = { 1, 45, 47 };
    const int even_count = 48;

    ff_sbrdsp_init(&dsp);

    for (fn = 0; fn < 4; fn++) {
        int c;
        for (c = 0; c < 3; c++) {
            struct {
                float y[64][2];
                uint32_t tail[TAIL_WORDS];
            } *buf;
            float s_m[64];
            float q_filt[64];
            int m_max = odd_counts[c];
            int kx = 64 - m_max;
            int i;

            buf = av_mallocz(sizeof(*buf));
            if (!buf)
                return AVERROR(ENOMEM);
            for (i = 0; i < TAIL_WORDS; i++)
                buf->tail[i] = CANARY;
            for (i = 0; i < 64; i++) {
                s_m[i] = 0.f;
                q_filt[i] = 1.f;
            }
            dsp.hf_apply_noise[fn](buf->y + kx, s_m, q_filt, 0, kx, m_max);
            if (!canary_unchanged(buf->tail)) {
                fprintf(stderr,
                        "hf_apply_noise_%d wrote past the QMF row for odd "
                        "m_max=%d (kx=%d)\n",
                        fn, m_max, kx);
                failed = 1;
            }
            av_freep(&buf);
        }

        /* Multiple of four bands ends on the row boundary for both NEON and SSE2. */
        {
            struct {
                float y[64][2];
                uint32_t tail[TAIL_WORDS];
            } *buf;
            float s_m[64];
            float q_filt[64];
            int kx = 64 - even_count;
            int i;

            buf = av_mallocz(sizeof(*buf));
            if (!buf)
                return AVERROR(ENOMEM);
            for (i = 0; i < TAIL_WORDS; i++)
                buf->tail[i] = CANARY;
            for (i = 0; i < 64; i++) {
                s_m[i] = 0.f;
                q_filt[i] = 1.f;
            }
            dsp.hf_apply_noise[fn](buf->y + kx, s_m, q_filt, 3, kx, even_count);
            if (!canary_unchanged(buf->tail)) {
                fprintf(stderr,
                        "hf_apply_noise_%d wrote past the QMF row for an "
                        "exact band count\n",
                        fn);
                failed = 1;
            }
            av_freep(&buf);
        }
    }
    return failed ? -1 : 0;
}

static int test_decoder_path(void)
{
    const AVCodec *codec;
    AVCodecContext *avctx = NULL;
    AVPacket *pkt = NULL;
    AVFrame *frame = NULL;
    AACContext *ac;
    ChannelElement *che;
    SpectralBandReplication *sbr;
    SBRData *ch;
    uint8_t extradata[8];
    uint8_t packet[3][64];
    int packet_size[3] = { 0, 0, 0 };
    /* Frame 0 fills q_temp past the later band count. Frame 1 keeps that
     * tail and flips Ypos. Frame 2 uses the smaller odd count on Y[1], so
     * the extra noise sample is added to the gain row that follows Y. */
    static const int frame_header[] = { 1, 0, 1 };
    static const int frame_start[] = { 4, 0, 8 };
    PutBitContext asc;
    int extra_bytes, nframe;
    int ret, failed = 0;
    float saved_gain[2];

    memset(extradata, 0, sizeof(extradata));
    init_put_bits(&asc, extradata, sizeof(extradata));
    write_asc(&asc);
    flush_put_bits(&asc);
    extra_bytes = (put_bits_count(&asc) + 7) / 8;

    for (nframe = 0; nframe < 3; nframe++) {
        if (build_frame(packet[nframe], sizeof(packet[nframe]),
                        &packet_size[nframe], frame_header[nframe],
                        frame_start[nframe]) < 0) {
            fprintf(stderr, "failed to build HE-AAC frame %d\n", nframe);
            return -1;
        }
    }

    codec = avcodec_find_decoder(AV_CODEC_ID_AAC);
    if (!codec) {
        fprintf(stderr, "AAC decoder is not available\n");
        return -1;
    }
    avctx = avcodec_alloc_context3(codec);
    pkt = av_packet_alloc();
    frame = av_frame_alloc();
    if (!avctx || !pkt || !frame) {
        failed = 1;
        goto done;
    }

    avctx->extradata = av_mallocz(extra_bytes + AV_INPUT_BUFFER_PADDING_SIZE);
    if (!avctx->extradata) {
        failed = 1;
        goto done;
    }
    memcpy(avctx->extradata, extradata, extra_bytes);
    avctx->extradata_size = extra_bytes;

    ret = avcodec_open2(avctx, codec, NULL);
    if (ret < 0) {
        fprintf(stderr, "avcodec_open2 failed: %d\n", ret);
        failed = 1;
        goto done;
    }

    for (nframe = 0; nframe < 3; nframe++) {
        pkt->data = packet[nframe];
        pkt->size = packet_size[nframe];
        ret = avcodec_send_packet(avctx, pkt);
        if (ret < 0) {
            fprintf(stderr, "send_packet %d failed: %d\n", nframe, ret);
            failed = 1;
            goto done;
        }
        ret = avcodec_receive_frame(avctx, frame);
        if (ret < 0) {
            fprintf(stderr, "receive_frame %d failed: %d\n", nframe, ret);
            failed = 1;
            goto done;
        }
        av_frame_unref(frame);
    }

    ac = avctx->priv_data;
    che = ac->che[TYPE_SCE][0];
    if (!che) {
        fprintf(stderr, "SCE was not allocated\n");
        failed = 1;
        goto done;
    }
    sbr = &che->sbr;
    ch = &sbr->data[0];

    fprintf(stderr,
            "sbr start=%d rate=%d core=%d k0=%d k2=%d kx=%d m=%d sum=%d "
            "t_env=%u Ypos=%d smoothing=%u num_env=%d e_a=%d,%d\n",
            sbr->start, sbr->sample_rate, ac->oc[1].m4ac.sample_rate,
            sbr->k[0], sbr->k[2], sbr->kx[1], sbr->m[1],
            sbr->kx[1] + sbr->m[1],
            ch->t_env[ch->bs_num_env], ch->Ypos, sbr->bs_smoothing_mode,
            ch->bs_num_env, ch->e_a[0], ch->e_a[1]);
    fprintf(stderr, "gain %a %a g_temp %a %a\n",
            sbr->gain[0][0], sbr->gain[0][1],
            ch->g_temp[0][0], ch->g_temp[0][1]);

    if (offsetof(SBRData, g_temp) !=
        offsetof(SBRData, Y) + sizeof(ch->Y)) {
        fprintf(stderr, "g_temp does not follow Y; layout assumption failed\n");
        failed = 1;
        goto done;
    }

    /*
     * The frame is what an untrusted HE-AAC file supplies. When SBR ran with
     * smoothing off, time slot 0's gain row was copied into g_temp before
     * noise. A store past the last QMF bin of row 37 lands on g_temp[0][0]
     * and g_temp[0][1] and replaces those gains.
     */
    if (sbr->start && sbr->bs_smoothing_mode && ch->bs_num_env > 0 &&
        sbr->kx[1] + sbr->m[1] == 64 && (sbr->m[1] & 1) &&
        ch->Ypos == 1) {
        saved_gain[0] = sbr->gain[0][0];
        saved_gain[1] = sbr->gain[0][1];
        if (memcmp(ch->g_temp[0], saved_gain, sizeof(saved_gain)) != 0) {
            fprintf(stderr,
                    "decoder wrote past the QMF buffer into g_temp "
                    "(gain %a %a, g_temp %a %a)\n",
                    saved_gain[0], saved_gain[1],
                    ch->g_temp[0][0], ch->g_temp[0][1]);
            failed = 1;
        }
    } else if (sbr->start) {
        fprintf(stderr, "crafted frame did not reach the noise overflow path\n");
        failed = 1;
    }

done:
    avcodec_free_context(&avctx);
    av_packet_free(&pkt);
    av_frame_free(&frame);
    return failed ? -1 : 0;
}

int main(void)
{
    int ret;

    av_log_set_level(AV_LOG_ERROR);
    ret = test_noise_functions();
    if (test_decoder_path() < 0)
        ret = -1;
    return ret < 0 ? 1 : 0;
}
