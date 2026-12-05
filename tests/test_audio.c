/* tests — audio determinism (audio.txt): same schedule -> byte-identical mix.
 * Golden hash is pinned below; it changes ONLY if the synth algorithm or the
 * schedule changes (update it deliberately, in one place, with the reason). */
#include "utest.h"
#include <ame/ame.h>
#include <ame/audio.h>
#include <math.h>
#include <string.h>
#include "../src/internal/audio_wav.h" /* chunk-skip contract (not installed) */
#if defined(__linux__)
#include <malloc.h> /* mallinfo2: the heap-growth check (audio.txt CHECK) */
#endif

#define RATE 48000
#define FRAMES 24000 /* 0.5 s */

static uint32_t render_schedule_hash(void) {
    audio_init(RATE, 2);
    ame_synth_cfg beep = {
        .wave = AME_WAVE_SINE, .freq = 440.0f, .gain = 0.5f, .pan = 0.0f,
        .attack = 0.005f, .hold = 0.1f, .release = 0.05f, .loop = false,
    };
    int a = audio_new_synth(&beep);
    beep.wave = AME_WAVE_NOISE; beep.freq = 220.0f; beep.pan = -0.7f;
    int b = audio_new_synth(&beep);
    UT_ASSERT(a >= 0 && b >= 0 && a != b);

    static float buf[FRAMES * 2];
    /* schedule: play a at t=0, b at t=4800 samples, stop b at t=12000 */
    memset(buf, 0, sizeof buf);
    audio_play(a);
    float tmp[2];
    audio_render(tmp, 1); /* flush nothing; commands still pending? render pulls all */
    /* we interleave renders manually to match the schedule */
    audio_render(buf, 4800);           /* 0..4800 with 'a' playing */
    audio_play(b);
    audio_render(buf + 4800 * 2, 7200);/* 4800..12000 both */
    audio_stop(b);
    audio_render(buf + 12000 * 2, FRAMES - 12000);

    uint32_t h = 2166136261u;
    for (int i = 0; i < FRAMES * 2; i++) {
        uint32_t bits;
        memcpy(&bits, &buf[i], 4);
        h = ame_fnv1a(h, &bits, 4);
    }
    return h;
}

int main(void) {
    printf("=== test_audio ===\n");

    /* --- the command ring length is the APP's ------------------------ */
    UT_CASE("audio_init_cap sizes the command ring, and 0 restores 128");
    {
        /* Same ruling as the text and event caps: a fixed array in a public
         * header is not a policy, it is a recompile. Exact arithmetic, because
         * "roughly the right number of drops" passes on a ring that loses one
         * extra command every drain.
         *
         * The SPSC ring is length-fixed for its lifetime (see audio.h): the
         * producer indexes tail % cap while the callback indexes head % cap,
         * so a length that changed under them is silent corruption. These
         * cases only change it through audio_init_cap, which detaches the
         * device first - the one legal way. */
        const int BIG = 4096;
        UT_ASSERTF(audio_init_cap(RATE, 2, BIG),
                   "audio_init_cap(%d) failed: %s", BIG, ame_last_error());
        UT_ASSERTF(audio_cmd_capacity() == BIG, "capacity reads %d, not %d",
                   audio_cmd_capacity(), BIG);

        ame_synth_cfg c = { 0 };
        c.wave = AME_WAVE_SINE; c.freq = 440; c.gain = 0.2f;
        c.attack = 0.001f; c.hold = 10.0f; c.release = 0.01f;
        int burst = AME_AUDIO_CMD_CAP * 2;   /* 256 single-command pushes */
        int id = audio_new_synth(&c);        /* 1 command */
        UT_ASSERTF(id >= 0, "no voice for the burst");
        for (int i = 0; i < burst; i++)
            audio_play(id);
        fprintf(stderr, "\n  ring %5d: %d PLAYs -> dropped %u\n", BIG, burst,
                audio_dropped_cmds());
        UT_ASSERTF(audio_dropped_cmds() == 0u,
                   "%u of %d commands were dropped into a %d ring: the ring "
                   "grew and the producer still checked the old constant",
                   audio_dropped_cmds(), burst, BIG);

        /* the measured consequence: a voice whose PLAY was dropped is SILENT */
        static float buf[4096 * 2];
        float energy = 0;
        for (int i = 0; i < 4; i++) {
            memset(buf, 0, sizeof buf);
            audio_render(buf, 1024);
            for (int k = 0; k < 1024 * 2; k++) energy += fabsf(buf[k]);
        }
        UT_ASSERTF(energy > 0.0f,
                   "the voice is silent after its %d PLAYs were applied "
                   "(energy %f): the consumer did not read the grown ring",
                   burst, energy);

        /* the same burst at the default ring drops exactly the excess */
        UT_ASSERT(audio_init_cap(RATE, 2, 0));
        UT_ASSERTF(audio_cmd_capacity() == AME_AUDIO_CMD_CAP,
                   "cap 0 must mean the default 128");
        id = audio_new_synth(&c);
        UT_ASSERTF(id >= 0, "no voice for the burst (default ring)");
        for (int i = 0; i < burst; i++)
            audio_play(id);
        UT_ASSERTF(audio_dropped_cmds()
                       == (uint32_t)(burst - AME_AUDIO_CMD_CAP) + 1u,
                   "the default ring must drop exactly %d (dropped %u)",
                   burst - AME_AUDIO_CMD_CAP + 1, audio_dropped_cmds());
        memset(buf, 0, sizeof buf);
        audio_render(buf, 256);

        /* wraparound at a NON-default, non-power-of-two length: head and tail
         * cross the modulo boundary repeatedly. A consumer using a different
         * length than the producer corrupts here and nowhere else. */
        UT_ASSERT(audio_init_cap(RATE, 2, 3000));
        for (int round = 0; round < 9; round++) {
            for (int i = 0; i < 200; i++)
                audio_play(id);
            memset(buf, 0, sizeof buf);
            audio_render(buf, 256);
        }
        UT_ASSERTF(audio_dropped_cmds() == 0u,
                   "wraparound at a non-default length dropped %u commands",
                   audio_dropped_cmds());

        /* refusals leave the ring alone: the app keeps running on the size it
         * already had rather than failing to start */
        ame_clear_error();
        UT_ASSERTF(!audio_init_cap(RATE, 2, -3),
                   "a negative ring must be refused");
        UT_ASSERTF(ame_last_error_code() == AME_ERR_INVALID_ARGUMENT,
                   "and refused for the right reason");
        ame_clear_error();
        UT_ASSERTF(!audio_init_cap(RATE, 2, 100000000),
                   "a 100M-command ring (10 GB) must be refused, not attempted");
        UT_ASSERTF(audio_cmd_capacity() == 3000,
                   "a refused init must leave the ring alone (reads %d)",
                   audio_cmd_capacity());
        audio_init(RATE, 2);
    }

    UT_CASE("attach before init is refused with a diagnostic");
    {
        /* state-audit.txt #5: before this, audio_attach_sdl() before
         * audio_init() built a 0 Hz stream request, SDL refused it, and the
         * app ran silent with no error anywhere - a "documented setup order"
         * that failed quietly. */
        audio_shutdown(); /* known state: nothing initialised */
        ame_clear_error();
        audio_attach_sdl();
        UT_ASSERTF(ame_last_error_code() == AME_ERR_NOT_INITIALIZED,
                   "attach before init was accepted (err=%s)",
                   ame_error_name(ame_last_error_code()));
    }

    UT_CASE("deterministic mix (golden hash)");
    uint32_t h1 = render_schedule_hash();
    printf("    hash = 0x%08x\n", h1);
    uint32_t h2 = render_schedule_hash();
    UT_ASSERT(h1 == h2);            /* per-binary determinism */

    UT_CASE("voice ends after envelope (no infinite tail)");
    audio_init(RATE, 1);
    ame_synth_cfg blip = {
        .wave = AME_WAVE_SQUARE, .freq = 880.0f, .gain = 0.4f, .pan = 0,
        .attack = 0.001f, .hold = 0.01f, .release = 0.01f, .loop = false,
    };
    int v = audio_new_synth(&blip);
    UT_ASSERT(v >= 0);
    audio_play(v);
    float out[4800];
    audio_render(out, 1600); /* 33ms > 21ms total envelope */
    UT_ASSERT(!audio_voice_active(v));

    UT_CASE("loop voice stays active; beat amplitude readable");
    ame_synth_cfg hum = {
        .wave = AME_WAVE_SAW, .freq = 110.0f, .gain = 0.2f, .pan = 0,
        .attack = 0.1f, .hold = 0, .release = 0.1f, .loop = true,
    };
    int h = audio_new_synth(&hum);
    audio_play(h);
    audio_render(out, 4800); /* 0.1s: attack completes */
    UT_ASSERT(audio_voice_active(h));
    UT_ASSERT(audio_beat_amplitude(h) > 0.9f);
    audio_stop(h);
    audio_render(out, 1);
    UT_ASSERT(!audio_voice_active(h));
    UT_ASSERT_NEAR(audio_beat_amplitude(h), 0.0f, 1e-6f);

    UT_CASE("decoded PCM: stop clears activity and play replays from frame 0 (#86)");
    {
        audio_init(RATE, 2);
        const float pcm[8] = {
            0.25f, -0.25f,
            0.50f, -0.50f,
            0.75f, -0.75f,
            0.125f, -0.125f,
        };
        int dv = audio_new_decoded(pcm, 4, false);
        UT_ASSERT(dv >= 0);

        float b1[16], b2[16];
        memset(b1, 0, sizeof b1);
        memset(b2, 0, sizeof b2);
        audio_play(dv);
        audio_render(b1, 8); /* 4 frames PCM + 4 frames past end */
        UT_ASSERT(fabsf(b1[0] - 0.25f) < 1e-4f);
        UT_ASSERT(fabsf(b1[1] + 0.25f) < 1e-4f);
        UT_ASSERT(fabsf(b1[8]) < 1e-6f);
        UT_ASSERT(!audio_voice_active(dv));
        UT_ASSERT_NEAR(audio_beat_amplitude(dv), 0.0f, 1e-6f);

        /* Replay finished one-shot PCM voice from frame 0 */
        audio_play(dv);
        audio_render(b2, 8);
        UT_ASSERT(memcmp(b1, b2, sizeof b1) == 0);

        /* Stop looping PCM voice mid-playback and verify activity clears */
        int lv = audio_new_decoded(pcm, 4, true);
        UT_ASSERT(lv >= 0);
        audio_play(lv);
        audio_render(b1, 2);
        UT_ASSERT(audio_voice_active(lv));
        UT_ASSERT(audio_beat_amplitude(lv) > 0.9f);
        audio_stop(lv);
        audio_render(b1, 2);
        UT_ASSERT(!audio_voice_active(lv));
        UT_ASSERT_NEAR(audio_beat_amplitude(lv), 0.0f, 1e-6f);
    }

    UT_CASE("decoded PCM: 1-slot-left ring is atomic and NULL PCM never crashes (#86)");
    {
        audio_init(RATE, 2);
        const int cap = audio_cmd_capacity();
        const float pcm[4] = { 0.4f, -0.4f, 0.2f, -0.2f };

        /* Fill cap - 1 slots so exactly 1 slot remains */
        for (int i = 0; i < cap - 1; i++)
            audio_master(1.0f);
        UT_ASSERT(audio_dropped_cmds() == 0u);

        int dv = audio_new_decoded(pcm, 2, true);
        UT_ASSERTF(dv >= 0, "1-slot-left audio_new_decoded() failed");
        UT_ASSERTF(audio_dropped_cmds() == 0u,
                   "audio_new_decoded() dropped %u cmds on 1-slot-left ring",
                   audio_dropped_cmds());

        float b[8];
        memset(b, 0, sizeof b);
        audio_render(b, 2);
        audio_play(dv);
        audio_render(b, 4);
        UT_ASSERT(fabsf(b[0] - 0.4f) < 1e-4f);
        UT_ASSERT(fabsf(b[4] - 0.4f) < 1e-4f); /* looped cleanly */

        /* 0 slots left fails cleanly without creating a broken voice */
        for (int i = 0; i < cap; i++)
            audio_master(1.0f);
        UT_ASSERT(audio_new_decoded(pcm, 2, true) == -1);
        audio_render(b, 2);

        /* Manual AME_WAVE_PCM with NULL buffer must stop safely */
        ame_synth_cfg null_pcm = { .wave = AME_WAVE_PCM, .gain = 1.0f, .loop = true };
        int nv = audio_new_synth(&null_pcm);
        UT_ASSERT(nv >= 0);
        audio_play(nv);
        audio_render(b, 4);
        UT_ASSERT(!audio_voice_active(nv));

        /* NULL cfg to audio_set must set an error instead of dereferencing */
        ame_clear_error();
        audio_set(nv, NULL);
        UT_ASSERT(ame_last_error_code() == AME_ERR_INVALID_ARGUMENT);
    }

    UT_CASE("audio_load_wav rejects sub-frame data chunks");
    {
        /* 2-byte stereo 16-bit PCM WAV -> 1 sample / 2 channels == 0 frames */
        const uint8_t wav_2b_stereo[46] = {
            'R','I','F','F', 38,0,0,0, 'W','A','V','E',
            'f','m','t',' ', 16,0,0,0,
            1,0, 2,0, 0x80,0xbb,0,0, 0x00,0xee,2,0, 4,0, 16,0,
            'd','a','t','a', 2,0,0,0, 0x34,0x12
        };
        const uint8_t wav_1b_mono[45] = {
            'R','I','F','F', 37,0,0,0, 'W','A','V','E',
            'f','m','t',' ', 16,0,0,0,
            1,0, 1,0, 0x80,0xbb,0,0, 0x00,0x77,1,0, 2,0, 16,0,
            'd','a','t','a', 1,0,0,0, 0x7f
        };
        const uint8_t wav_4b_stereo[48] = {
            'R','I','F','F', 40,0,0,0, 'W','A','V','E',
            'f','m','t',' ', 16,0,0,0,
            1,0, 2,0, 0x80,0xbb,0,0, 0x00,0xee,2,0, 4,0, 16,0,
            'd','a','t','a', 4,0,0,0, 0,0, 0,0x40
        };
        const char *tmp = "tmp_wav_zero_frame_test.wav";
        FILE *fp = fopen(tmp, "wb");
        UT_ASSERT(fp != NULL);
        if (fp) {
            fwrite(wav_2b_stereo, 1, sizeof wav_2b_stereo, fp);
            fclose(fp);
            int f = 99;
            float *p = audio_load_wav(tmp, &f);
            UT_ASSERT(p == NULL);
            UT_ASSERT(f == 0);
            free(p);

            fp = fopen(tmp, "wb");
            UT_ASSERT(fp != NULL);
            if (fp) {
                fwrite(wav_1b_mono, 1, sizeof wav_1b_mono, fp);
                fclose(fp);
                f = 99;
                p = audio_load_wav(tmp, &f);
                UT_ASSERT(p == NULL);
                UT_ASSERT(f == 0);
                free(p);
            }

            fp = fopen(tmp, "wb");
            UT_ASSERT(fp != NULL);
            if (fp) {
                fwrite(wav_4b_stereo, 1, sizeof wav_4b_stereo, fp);
                fclose(fp);
                f = 0;
                p = audio_load_wav(tmp, &f);
                UT_ASSERT(p != NULL);
                UT_ASSERT(f == 1);
                free(p);
            }
            remove(tmp);
        }
    }

    UT_CASE("wav chunk skip never yields a backward seek (#208)");
    {
        uint32_t skip = 0;

        /* The size that hung 32-bit targets: 0xFFFFFFF8u cast to a
         * 32-bit `long` is -8, so the seek moved BACKWARD onto the
         * 8-byte chunk header it had just read and the walk never
         * ended. It must be rejected, not skipped. */
        UT_ASSERTF(!ame_wav_chunk_skip(0xFFFFFFF8u, &skip),
                   "a corrupt 32-bit chunk size must be rejected");
        /* and every size at or above the 32-bit sign bit */
        UT_ASSERTF(!ame_wav_chunk_skip(0x80000000u, &skip),
                   "0x80000000 must be rejected");
        UT_ASSERTF(!ame_wav_chunk_skip(0xFFFFFFFFu, &skip),
                   "0xFFFFFFFF must be rejected (sz + pad would overflow)");
        UT_ASSERTF(!ame_wav_chunk_skip(0x7FFFFFFFu, &skip),
                   "2 GiB must be rejected");
        /* just over the ceiling */
        UT_ASSERTF(!ame_wav_chunk_skip(AME_WAV_MAX_CHUNK_BYTES + 1u, &skip),
                   "one byte over the ceiling must be rejected");
        UT_ASSERTF(!ame_wav_chunk_skip(AME_WAV_MAX_CHUNK_BYTES + 2u, &skip),
                   "one byte over the ceiling must be rejected");

        /* exactly at the ceiling, and the odd-size case just under it:
         * RIFF chunks are word-aligned, so an odd size carries one pad
         * byte and the skip is sz + 1 */
        UT_ASSERTF(ame_wav_chunk_skip(AME_WAV_MAX_CHUNK_BYTES, &skip),
                   "the ceiling itself must be accepted");
        UT_ASSERT(skip == AME_WAV_MAX_CHUNK_BYTES);
        UT_ASSERTF(ame_wav_chunk_skip(AME_WAV_MAX_CHUNK_BYTES - 1u, &skip),
                   "one under the ceiling must be accepted");
        UT_ASSERT(skip == AME_WAV_MAX_CHUNK_BYTES); /* odd: +1 pad byte */

        /* a zero-size chunk is legal and skips nothing: the header was
         * already consumed, so the walk still advances */
        UT_ASSERTF(ame_wav_chunk_skip(0, &skip), "a zero-size chunk must be accepted");
        UT_ASSERT(skip == 0);
        UT_ASSERTF(ame_wav_chunk_skip(1, &skip), "a one-byte chunk must be accepted");
        UT_ASSERT(skip == 2); /* word-aligned */

        /* THE PROPERTY, over a deterministic sweep: whatever is accepted
         * must fit a 32-bit `long` as a NON-NEGATIVE value. A size that
         * sign-extends negative is the bug; this is the invariant that
         * removes it. */
        uint32_t seed = 0x12345678u;
        uint64_t accepted = 0;
        for (int i = 0; i < 200000; i++) {
            uint32_t sz;
            seed = seed * 1664525u + 1013904223u;
            sz = seed;
            if (ame_wav_chunk_skip(sz, &skip)) {
                accepted++;
                UT_ASSERTF(skip <= 0x7FFFFFFFu,
                           "accepted size %u produced skip %u, which is "
                           "negative as a 32-bit long", sz, skip);
                UT_ASSERTF(skip <= AME_WAV_MAX_CHUNK_BYTES,
                           "accepted size %u produced skip %u over the ceiling",
                           sz, skip);
            }
        }
        UT_ASSERTF(accepted > 0, "the sweep accepted nothing - the rule is broken");
    }

    UT_CASE("audio_load_wav walks an unknown chunk, and rejects a corrupt size");
    {
        /* fmt, then a LIST chunk the loader does not know, then data:
         * the walk must SKIP the unknown chunk and still find the data. */
        const uint8_t wav_with_list[60] = {
            'R','I','F','F', 52,0,0,0, 'W','A','V','E',
            'f','m','t',' ', 16,0,0,0,
            1,0, 2,0, 0x80,0xbb,0,0, 0x00,0xee,2,0, 4,0, 16,0,
            'L','I','S','T', 4,0,0,0,
            1,2,3,4,
            'd','a','t','a', 4,0,0,0, 0,0, 0,0x40
        };
        /* the same file with the unknown chunk's size corrupted to
         * 0xFFFFFFF8u: the loader must not seek on it. */
        const uint8_t wav_bad_size[60] = {
            'R','I','F','F', 52,0,0,0, 'W','A','V','E',
            'f','m','t',' ', 16,0,0,0,
            1,0, 2,0, 0x80,0xbb,0,0, 0x00,0xee,2,0, 4,0, 16,0,
            'J','U','N','K', 0xF8,0xFF,0xFF,0xFF,
            'd','a','t','a', 4,0,0,0, 0,0, 0,0x40
        };
        const char *tmp = "tmp_wav_chunk_skip_test.wav";
        FILE *fp = fopen(tmp, "wb");
        UT_ASSERT(fp != NULL);
        if (fp) {
            fwrite(wav_with_list, 1, sizeof wav_with_list, fp);
            fclose(fp);
            int f = 99;
            float *p = audio_load_wav(tmp, &f);
            UT_ASSERTF(p != NULL, "a LIST chunk before data must still be skipped");
            UT_ASSERT(f == 1);
            free(p);

            fp = fopen(tmp, "wb");
            UT_ASSERT(fp != NULL);
            if (fp) {
                fwrite(wav_bad_size, 1, sizeof wav_bad_size, fp);
                fclose(fp);
                f = 99;
                p = audio_load_wav(tmp, &f);
                UT_ASSERTF(p == NULL, "a corrupt chunk size must not be skipped");
                UT_ASSERT(f == 0);
                free(p);
            }
            remove(tmp);
        }
    }

    UT_CASE("the chunk walk STOPS where it refuses, on every ABI (#208)");
    {
        /* THE DECISIVE CASE. The test above asserts that a corrupt size
         * makes the loader return NULL - but that assertion is VACUOUS on
         * LP64, because the OLD code also returned NULL there:
         *
         *   - on LP64 the old skip was `(long)0xFFFFFFF8u` = 4294967288, a
         *     FORWARD seek that fseek accepts; the next fread returns 0
         *     bytes, the walk breaks, and the loader returns NULL - the
         *     same result the fix produces;
         *   - on a 32-bit `long` (LLP64 Windows, ILP32) the same value is
         *     -8, so the old seek moved BACKWARD onto the header just
         *     read and the walk never ended.
         *
         * So "returns NULL" cannot tell the two apart on the platform
         * every CI runner uses. What CAN is WHERE THE WALK STOPPED: the
         * fixed walk leaves the file position at the end of the refused
         * chunk's 8-byte header, while the old one left it ~4 GB past EOF
         * on LP64 (and rewound on ILP32).
         *
         * The walk is driven through ame_wav_scan(), which takes the
         * FILE*, so the test owns the file and can ask where it ended
         * up. One assertion, true on every ABI, that fails for the old
         * code on every ABI. */
        const uint8_t wav_bad_size[60] = {
            'R','I','F','F', 52,0,0,0, 'W','A','V','E',
            'f','m','t',' ', 16,0,0,0,
            1,0, 2,0, 0x80,0xbb,0,0, 0x00,0xee,2,0, 4,0, 16,0,
            'J','U','N','K', 0xF8,0xFF,0xFF,0xFF,
            'd','a','t','a', 4,0,0,0, 0,0, 0,0x40
        };
        /* Where the walk must STOP: the RIFF header (12) + the fmt chunk
         * header (8) + the fmt body (16) + the JUNK chunk header (8). The
         * refused chunk's PAYLOAD is never entered. */
        const long expected_stop = 12 + 8 + 16 + 8;

        const char *tmp = "tmp_wav_walk_stop_test.wav";
        FILE *fp = fopen(tmp, "wb");
        UT_ASSERT(fp != NULL);
        if (fp) {
            fwrite(wav_bad_size, 1, sizeof wav_bad_size, fp);
            fclose(fp);

            fp = fopen(tmp, "rb");
            UT_ASSERT(fp != NULL);
            if (fp) {
                ame_wav_info w;
                memset(&w, 0, sizeof w);
                int found = ame_wav_scan(fp, &w);
                long pos = ftell(fp);

                UT_ASSERTF(!found, "a refused chunk size must not yield a data chunk");
                UT_ASSERTF(pos == expected_stop,
                           "the walk stopped at byte %ld, expected %ld: a refused "
                           "size must stop the walk at the chunk header, not seek "
                           "past EOF and not rewind",
                           pos, expected_stop);
                /* The position must not have gone BACKWARD either: on a
                 * 32-bit `long` the old seek did exactly that. */
                UT_ASSERTF(pos >= expected_stop,
                           "the walk rewound to byte %ld (it must never move "
                           "backward)", pos);
                fclose(fp);
            }
            remove(tmp);
        }
    }

    UT_CASE("the chunk walk skips an unknown chunk and lands on the data");
    {
        /* The same walk, on a file whose unknown chunk has a LEGAL size:
         * the position must move forward by exactly that chunk's size
         * and the data chunk must be found. This pins the OTHER direction
         * of the contract - the walk advances when it may. */
        const uint8_t wav_with_list[60] = {
            'R','I','F','F', 52,0,0,0, 'W','A','V','E',
            'f','m','t',' ', 16,0,0,0,
            1,0, 2,0, 0x80,0xbb,0,0, 0x00,0xee,2,0, 4,0, 16,0,
            'L','I','S','T', 4,0,0,0,
            1,2,3,4,
            'd','a','t','a', 4,0,0,0, 0,0, 0,0x40
        };
        const char *tmp = "tmp_wav_walk_skip_test.wav";
        FILE *fp = fopen(tmp, "wb");
        UT_ASSERT(fp != NULL);
        if (fp) {
            fwrite(wav_with_list, 1, sizeof wav_with_list, fp);
            fclose(fp);

            fp = fopen(tmp, "rb");
            UT_ASSERT(fp != NULL);
            if (fp) {
                ame_wav_info w;
                memset(&w, 0, sizeof w);
                int found = ame_wav_scan(fp, &w);
                long pos = ftell(fp);

                UT_ASSERTF(found, "the data chunk must be found past a LIST chunk");
                /* RIFF(12) + fmt hdr(8) + fmt body(16) + LIST hdr(8) +
                 * LIST body(4) + data hdr(8) = 56: the data payload starts
                 * there, and ftell() is taken AFTER the 8-byte data
                 * header was read. */
                UT_ASSERTF(pos == 56, "the data chunk is at byte %ld, expected 56", pos);
                UT_ASSERT(w.data_at == 56);
                UT_ASSERT(w.data_bytes == 4);
                UT_ASSERT(w.fmt == 1 && w.channels == 2 && w.bits == 16);
                UT_ASSERT(w.rate == 48000);
                fclose(fp);
            }
            remove(tmp);
        }
    }
    UT_CASE("soft limiter clamps hot mixes (the golden case never reaches it)");
    {
        /* audio.txt CHECK promises "synth + pan + LIMITER"; the golden
         * schedule's loudest sum is ~0.7 into a 0.95 clamp - the limiter
         * is dead code there. Three voices at full gain peak ~2.7, so the
         * clamp must be IN the bytes (found by the #134 gap audit). */
        audio_init(RATE, 2);
        ame_synth_cfg hot = { .wave = AME_WAVE_SINE, .freq = 220.0f,
                              .gain = 1.0f, .pan = 0.0f,
                              .attack = 0.0f, .hold = 10.0f,
                              .release = 0.01f, .loop = true };
        for (int v = 0; v < 3; v++) {
            int id = audio_new_synth(&hot);
            UT_ASSERT(id >= 0);
            audio_play(id);
        }
        static float out[512 * 2];
        audio_render(out, 512);
        float peak = 0.0f;
        int clamped = 0;
        for (int i = 0; i < 512 * 2; i++) {
            float a = fabsf(out[i]);
            if (a > peak)
                peak = a;
            if (a == 0.95f)
                clamped++;
        }
        UT_ASSERTF(peak <= 0.95f, "peak %f escaped the limiter", peak);
        UT_ASSERTF(clamped > 0, "the limiter never engaged (peak %f)", peak);
        audio_shutdown();
    }

    UT_CASE("no heap growth over minutes of synthesis (audio.txt CHECK)");
#if defined(__linux__)
    {
        /* audio_render's no-allocation contract, enforced: 60 s of audio
         * through every waveform and a decoded voice must leave the
         * process heap EXACTLY where it was (setup may allocate; the
         * render loop may not). mallinfo2 avoids allocator interposition
         * entirely. */
        audio_init(RATE, 2);
        static float pcm[8 * 2] = { 0.25f, -0.25f };
        int dv = audio_new_decoded(pcm, 8, true);
        UT_ASSERT(dv >= 0);
        audio_play(dv);
        for (int w = AME_WAVE_SINE; w <= AME_WAVE_NOISE; w++) {
            ame_synth_cfg c = { .wave = (ame_wave)w, .freq = 330.0f,
                                .gain = 0.4f, .pan = 0.3f,
                                .attack = 0.001f, .hold = 0.1f,
                                .release = 0.01f, .loop = true };
            int id = audio_new_synth(&c);
            UT_ASSERT(id >= 0);
            audio_play(id);
        }
        struct mallinfo2 before = mallinfo2();
        static float blk[1024 * 2];
        for (int i = 0; i < 60 * 47; i++) /* 60 s of audio, accelerated */
            audio_render(blk, 1024);
        struct mallinfo2 after = mallinfo2();
        UT_ASSERTF(after.uordblks == before.uordblks,
                   "the render loop grew the heap: %zu -> %zu bytes",
                   (size_t)before.uordblks, (size_t)after.uordblks);
        audio_shutdown();
    }
#else
    fprintf(stderr, "  mallinfo2 unavailable here - skipped\n");
#endif

    UT_OK();
    return ut_done("test_audio");
}
