/* tests — Ogg Opus decode (audio.txt: "decoded samples (opus/wav),
 * one C API for both"). The asset is BAKED at build time by
 * tools/mkopus_sine.c (libopus encode + hand-muxed Ogg container) -
 * deterministic, no binary files in the repo. Gated on opusfile like
 * math_cglm is gated on cglm: the test-only oracle pattern. */
#include "utest.h"
#include <ame/audio.h>
#include <ame/fs.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "baked_sine_opus.h" /* generated into tests/assets/ by the build */

static const char *opus_test_pref(void) {
    return "ame_opus_pref_test/";
}

#define RATE 48000
#define TONES_FRAMES (100 * 960) /* 2 s of sine (see mkopus_sine.c) */

static uint32_t ogg_crc32(const uint8_t *d, size_t n) {
    uint32_t c = 0;
    for (size_t i = 0; i < n; i++) {
        c ^= (uint32_t)d[i] << 24;
        for (int k = 0; k < 8; k++)
            c = (c & 0x80000000u) ? (c << 1) ^ 0x04c11db7u : (c << 1);
    }
    return c;
}

static size_t append_ogg_page(uint8_t *dst, uint8_t htype, int64_t granule,
                              uint32_t serial, uint32_t seq,
                              const uint8_t *pkt, size_t len) {
    uint8_t *p = dst;
    memcpy(p, "OggS", 4);
    p[4] = 0;
    p[5] = htype;
    for (int b = 0; b < 8; b++)
        p[6 + b] = (uint8_t)((uint64_t)granule >> (8 * b));
    for (int b = 0; b < 4; b++)
        p[14 + b] = (uint8_t)(serial >> (8 * b));
    for (int b = 0; b < 4; b++)
        p[18 + b] = (uint8_t)(seq >> (8 * b));
    p[22] = p[23] = p[24] = p[25] = 0;
    p[26] = 1;
    p[27] = (uint8_t)len;
    memcpy(p + 28, pkt, len);
    size_t total = 28 + len;
    uint32_t crc = ogg_crc32(p, total);
    for (int b = 0; b < 4; b++)
        p[22 + b] = (uint8_t)(crc >> (8 * b));
    return total;
}

static float out[2 * 48000 * 4]; /* render scratch */

int main(void) {
    printf("=== test_audio_opus ===\n");

    UT_CASE("engine built with opus decode");
    UT_ASSERT(audio_opus_available());

    UT_CASE("decode baked asset: duration/stereo/frequency/level");
    int frames = 0;
    float *pcm = audio_load_opus_mem(baked_sine_opus, baked_sine_opus_len,
                                     &frames);
    UT_ASSERTF(pcm, "decode failed");
    if (pcm) {
        /* preskip 312 + 2 s sine + padded tail: [1.95, 2.15] s window */
        UT_ASSERTF(frames > (int)(1.95f * RATE) && frames < (int)(2.15f * RATE),
                   "duration off: %d frames (%.2f s)", frames,
                   (float)frames / RATE);
        /* zero-crossing frequency: robust to codec noise, ~440 Hz */
        int zc = 0;
        int win = frames / 2; /* first half (pure sine region) */
        for (int i = 1; i < win; i++)
            if ((pcm[i * 2] >= 0) != (pcm[(i - 1) * 2] >= 0))
                zc++;
        float hz = (float)zc * 0.5f * RATE / (float)win;
        printf("    decoded %d frames, %.1f Hz\n", frames, hz);
        UT_ASSERTF(hz > 420.0f && hz < 460.0f, "freq off: %.1f Hz", hz);
        /* level: 0.5-amplitude sine -> rms in [0.30, 0.40] */
        double ms = 0;
        for (int i = 0; i < win; i++)
            ms += (double)pcm[i * 2] * pcm[i * 2];
        float rms = (float)sqrt(ms / win);
        UT_ASSERTF(rms > 0.28f && rms < 0.42f, "rms off: %.3f", rms);
        /* stereo: both channels carry the same signal */
        double lr = 0;
        for (int i = 0; i < win; i++)
            lr += fabs((double)pcm[i * 2] - pcm[i * 2 + 1]);
        UT_ASSERTF(lr / win < 1e-3, "channels differ: %f", lr / win);
    }

    UT_CASE("deterministic: decode twice, byte-identical");
    if (pcm) {
        int f2 = 0;
        float *again = audio_load_opus_mem(baked_sine_opus,
                                           baked_sine_opus_len, &f2);
        UT_ASSERT(again);
        UT_ASSERT(f2 == frames);
        UT_ASSERT(memcmp(again, pcm, (size_t)frames * 2 * sizeof(float)) == 0);
        free(again);
    }

    UT_CASE("corrupt blob rejected cleanly");
    {
        static uint8_t junk[64];
        memset(junk, 0x5A, sizeof junk);
        int f = 123;
        UT_ASSERT(audio_load_opus_mem(junk, sizeof junk, &f) == NULL);
        UT_ASSERT(f == 0);
        UT_ASSERT(audio_load_opus("/nonexistent.opus", &f) == NULL);
    }

    UT_CASE("plays through the mixer (PCM voice)");
    if (pcm) {
        audio_init(RATE, 2);
        int id = audio_new_decoded(pcm, frames, false);
        UT_ASSERTF(id >= 0, "voice alloc failed");
        audio_play(id);
        int blocks = 0;
        long nonzero = 0;
        /* env publishes during RENDER - check after the first block */
        do {
            memset(out, 0, sizeof out);
            audio_render(out, 480); /* 10 ms */
            for (int i = 0; i < 480 * 2; i++)
                if (out[i] != 0.0f)
                    nonzero++;
            blocks++;
        } while (audio_voice_active(id) && blocks < 400);
        printf("    played %d blocks (%.2f s), nonzero samples %ld\n",
               blocks, blocks / 100.0f, nonzero);
        UT_ASSERT(nonzero > 480 * 2); /* actually mixed */
        UT_ASSERT(!audio_voice_active(id)); /* ran to completion */
        free(pcm);
    }

    UT_CASE("downsampled 1-sample opus stream rejects 0 output frames");
    {
        /* 19-byte OpusHead (2 ch, preskip=312, 48k), 16-byte OpusTags,
         * and 1 CELT 20ms stereo silence frame trimmed at granule=313 (1 sample). */
        const uint8_t opus_head[19] = {
            'O','p','u','s','H','e','a','d', 1, 2, 0x38, 0x01,
            0x80, 0xbb, 0, 0, 0, 0, 0
        };
        const uint8_t opus_tags[16] = {
            'O','p','u','s','T','a','g','s', 0,0,0,0, 0,0,0,0
        };
        const uint8_t opus_pkt[3] = { 0xfc, 0xff, 0xfe };
        uint8_t ogg[128];
        size_t n = 0;
        n += append_ogg_page(ogg + n, 0x02, 0, 1, 0, opus_head, sizeof opus_head);
        n += append_ogg_page(ogg + n, 0x00, 0, 1, 1, opus_tags, sizeof opus_tags);
        n += append_ogg_page(ogg + n, 0x04, 313, 1, 2, opus_pkt, sizeof opus_pkt);

        audio_init(RATE, 2);
        int f = 0;
        float *p48 = audio_load_opus_mem(ogg, n, &f);
        UT_ASSERT(p48 != NULL);
        UT_ASSERT(f == 1);
        free(p48);

        /* At 8 kHz mixer rate: 1 * 8000 / 48000 == 0 output frames -> NULL */
        audio_init(8000, 2);
        f = 99;
        float *p8 = audio_load_opus_mem(ogg, n, &f);
        UT_ASSERT(p8 == NULL);
        UT_ASSERT(f == 0);
        free(p8);
        /* Restore the mixer rate for the following file-resolution test. */
        audio_init(RATE, 2);
    }

    UT_CASE("audio_load_opus resolves relative paths through ame_fs (issue #79)");
    {
        const ame_fs_ops ops = { opus_test_pref, NULL };
        ame_fs_set_ops(&ops);
        FILE *wf = ame_fs_fopen("sub_opus/sine.opus", "wb");
        UT_ASSERT(wf != NULL);
        if (wf) {
            UT_ASSERT(fwrite(baked_sine_opus, 1, baked_sine_opus_len, wf)
                      == baked_sine_opus_len);
            fclose(wf);
        }
        int pf = 0;
        float *ppcm = audio_load_opus("sub_opus/sine.opus", &pf);
        UT_ASSERT(ppcm != NULL);
        UT_ASSERT(pf == frames);
        free(ppcm);
        char rbuf[512];
        if (ame_fs_read_path("sub_opus/sine.opus", rbuf, sizeof rbuf))
            remove(rbuf);
        ame_fs_set_ops(NULL);
    }

    UT_OK();
    return ut_done("test_audio_opus");
}
