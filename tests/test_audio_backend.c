/* tests — audio backend abstraction (#134 Phase 1).
 *
 * Every backend this build compiles must create, take a known PCM pattern,
 * and destroy cleanly. A kind this build does NOT compile must fail with
 * AME_ERR_UNSUPPORTED (absence, never a stub) - so the suite is green on
 * sdl3, miniaudio AND dummy builds alike.
 *
 * The concurrency case drives the miniaudio SPSC ring from a producer thread
 * while the device callback drains it: its real assertions are ASan/TSan
 * cleanliness (acceptance criteria 5 and 7) plus the boring accounting. */
#include "utest.h"
#include <ame/ame.h>
#include <ame/audio.h>
#include <ame/audio_backend.h>
#include <SDL3/SDL.h>
#include <limits.h>
#include <stdatomic.h>
#include <string.h>
/* the test-only gate lives in the backend's internal contract */
#include "../src/internal/audio_backend_impl.h"

#define RATE 48000
#define CH 2

static const ame_audio_backend_kind KINDS[4] = {
    AME_AUDIO_BACKEND_SDL3, AME_AUDIO_BACKEND_MINIAUDIO,
    AME_AUDIO_BACKEND_WEB, AME_AUDIO_BACKEND_DUMMY,
};
static const char *KIND_NAMES[4] = { "sdl3", "miniaudio", "web", "dummy" };

static void fill_pattern(float *buf, int frames, int gen) {
    for (int f = 0; f < frames; f++)
        for (int c = 0; c < CH; c++)
            buf[f * CH + c] = (float)((f * 7 + gen) % 251) / 251.0f;
}

/* known pattern, three chunk sizes: what every backend must accept */
static bool submit_pattern(ame_audio_backend *be) {
    static float buf[1024 * CH];
    fill_pattern(buf, 1024, 1);
    return ame_audio_backend_submit(be, buf, 1024)
        && ame_audio_backend_submit(be, buf, 1)
        && ame_audio_backend_submit(be, buf, 0); /* 0 frames: a no-op, not an error */
}

typedef struct {
    ame_audio_backend *be;
    int calls, accepted;
} producer_args;

/* the strict quiescence gate: 0 idle, 1 armed, 2 blocked inside the
 * callback, 3 released */
typedef struct {
    _Atomic int state;
} quiesce_gate;

static void quiesce_gate_fn(void *user) {
    quiesce_gate *g = user;
    if (atomic_load_explicit(&g->state, memory_order_relaxed) != 1)
        return;
    atomic_store_explicit(&g->state, 2, memory_order_release);
    while (atomic_load_explicit(&g->state, memory_order_acquire) == 2) {
        /* spin: the callback is deliberately held INSIDE itself */
    }
}

typedef struct {
    ame_audio_backend *be;
    _Atomic int done;
} destroy_args;

static int SDLCALL run_destroy(void *ud) {
    destroy_args *a = ud;
    ame_audio_backend_destroy(a->be);
    atomic_store_explicit(&a->done, 1, memory_order_release);
    return 0;
}

static int SDLCALL producer(void *ud) {
    producer_args *a = ud;
    static float buf[256 * CH];
    fill_pattern(buf, 256, 5);
    for (int i = 0; i < 4000; i++) {
        a->calls++;
        if (ame_audio_backend_submit(a->be, buf, 256))
            a->accepted++;
    }
    return 0;
}

int main(void) {
    printf("=== test_audio_backend ===\n");

    UT_CASE("every compiled backend creates, names itself, takes PCM, destroys");
    {
        for (int k = 0; k < 3; k++) {
            ame_audio_backend *be =
                ame_audio_backend_create(KINDS[k], RATE, CH, 1024);
            if (!be) {
                /* not compiled into this build: absence must SAY so */
                UT_ASSERTF(ame_last_error_code() == AME_ERR_UNSUPPORTED,
                           "create(%s) failed for another reason: %s",
                           KIND_NAMES[k], ame_last_error());
                fprintf(stderr, "  %-8s not compiled in - skipped\n",
                        KIND_NAMES[k]);
                continue;
            }
            UT_ASSERTF(ame_audio_backend_active(be) == KINDS[k],
                       "create(%s) reports kind %d", KIND_NAMES[k],
                       (int)ame_audio_backend_active(be));
            UT_ASSERTF(ame_audio_backend_name(be)
                       && strcmp(ame_audio_backend_name(be), KIND_NAMES[k]) == 0,
                       "name is '%s', not '%s'",
                       ame_audio_backend_name(be) ? ame_audio_backend_name(be)
                                                  : "(null)",
                       KIND_NAMES[k]);
            UT_ASSERTF(submit_pattern(be),
                       "%s rejected a known PCM pattern", KIND_NAMES[k]);
            ame_audio_backend_destroy(be);
        }
        /* mono matters as much as stereo */
        ame_audio_backend *m = ame_audio_backend_create(AME_AUDIO_BACKEND_DUMMY,
                                                        RATE, 1, 0);
        UT_ASSERT(m != NULL);
        ame_audio_backend_destroy(m);
        ame_audio_backend_destroy(NULL); /* NULL-safe, like free() */
        UT_ASSERT(ame_audio_backend_active(NULL) == AME_AUDIO_BACKEND_DUMMY);
        UT_ASSERT(strcmp(ame_audio_backend_name(NULL), "none") == 0);
    }

    UT_CASE("dummy discards, sdl3/miniaudio accept without error");
    {
        for (int k = 0; k < 3; k++) {
            ame_audio_backend *be =
                ame_audio_backend_create(KINDS[k], RATE, CH, 1024);
            if (!be)
                continue; /* absent build: covered above */
            /* the CI case: a device that failed to open still ACCEPTS and
             * discards (silent handle) - "accept without error" holds with
             * or without audio hardware */
            static float buf[512 * CH];
            fill_pattern(buf, 512, 2);
            int took = 0;
            for (int i = 0; i < 1000; i++)
                if (ame_audio_backend_submit(be, buf, 512))
                    took++;
            UT_ASSERTF(took > 0, "%s accepted nothing at all", KIND_NAMES[k]);
            ame_audio_backend_destroy(be);
        }
    }

    UT_CASE("bad arguments fail loudly");
    {
        static float buf[64 * CH];
        UT_ASSERT(ame_audio_backend_create(AME_AUDIO_BACKEND_DUMMY, 0, CH, 0)
                  == NULL);
        UT_ASSERT(ame_last_error_code() == AME_ERR_INVALID_ARGUMENT);
        UT_ASSERT(ame_audio_backend_create(AME_AUDIO_BACKEND_DUMMY, RATE, 3, 0)
                  == NULL);
        UT_ASSERT(ame_last_error_code() == AME_ERR_INVALID_ARGUMENT);
        UT_ASSERT(ame_audio_backend_create(AME_AUDIO_BACKEND_DUMMY, RATE, CH, -1)
                  == NULL);
        UT_ASSERT(ame_last_error_code() == AME_ERR_INVALID_ARGUMENT);
        ame_audio_backend *be =
            ame_audio_backend_create(AME_AUDIO_BACKEND_DUMMY, RATE, CH, 0);
        UT_ASSERT(be != NULL);
        UT_ASSERT(!ame_audio_backend_submit(NULL, buf, 64));
        UT_ASSERT(!ame_audio_backend_submit(be, NULL, 64));
        UT_ASSERT(!ame_audio_backend_submit(be, buf, -1));
        ame_audio_backend_destroy(be);
    }

    UT_CASE("miniaudio: a chunk larger than the ring is dropped, not overflowed");
    {
        ame_audio_backend *be =
            ame_audio_backend_create(AME_AUDIO_BACKEND_MINIAUDIO, RATE, CH, 1024);
        if (!be) {
            fprintf(stderr, "  miniaudio not compiled in - skipped\n");
        } else {
            /* one chunk bigger than ANY ring the constructor sizes (>= 4096
             * frames) must be refused wholesale - drop-NEWEST, and the ring
             * pointer never advances past its bound */
            const int huge = 200000; /* frames: 400k samples > any cap */
            static float big[200000 * CH];
            fill_pattern(big, 4096, 3);
            UT_ASSERT(!ame_audio_backend_submit(be, big, huge));
            /* and the backend still works afterwards */
            UT_ASSERT(submit_pattern(be));
            ame_audio_backend_destroy(be);
        }
    }

    UT_CASE("miniaudio: SPSC ring survives a producer thread (ASan/TSan case)");
    {
        ame_audio_backend *be =
            ame_audio_backend_create(AME_AUDIO_BACKEND_MINIAUDIO, RATE, CH, 1024);
        if (!be) {
            fprintf(stderr, "  miniaudio not compiled in - skipped\n");
        } else {
            producer_args args = { be, 0, 0 };
            SDL_Thread *t = SDL_CreateThread(producer, "au_be_producer", &args);
            UT_ASSERT(t != NULL);
            SDL_WaitThread(t, NULL);
            UT_ASSERTF(args.calls == 4000, "producer made %d calls", args.calls);
            /* the first chunk cannot fail: the ring starts empty */
            UT_ASSERTF(args.accepted >= 1, "producer got %d accepted",
                       args.accepted);
            ame_audio_backend_destroy(be);
        }
    }

    UT_CASE("miniaudio: destroy() during active drain (quiescence stress)");
    {
        /* Contract item 2, black-box form (#134 discussion): fill the ring
         * while the device callback drains it, then destroy() IMMEDIATELY.
         * If ma_device_uninit() ever stops waiting for the in-flight
         * callback (ma_thread_wait today), the callback's memcpy into the
         * freed ring trips ASan/TSan in the CI sanitizer jobs. This proves
         * nothing about absence of the race on its own - it turns the
         * vendor's quiescence contract into a regression trap without
         * shipping test hooks inside the data callback. */
        /* No env forcing here: on runners without audio hardware the
         * backend falls back to miniaudio's null device by itself (the
         * reason the fallback exists), and on a machine WITH hardware the
         * real device drains - both exercise the same path. Setting
         * AME_AUDIO_MINIAUDIO_NULL from C would need a per-platform env
         * shim (SDL3 dropped SDL_setenv); the env var stays an operator
         * knob (env.txt), not test plumbing. */
        /* PHASE LETTERS, because "which line died" was unknowable (#247).
         * The first version printed nothing per round, so a Windows SEGFAULT
         * left six case banners and no attribution at all. Then a bare
         * "r<N>:CSD" landed, which resolved submit and destroy but NOT create -
         * and create is where the two-attempt init, the failed-WASAPI residue
         * and the start failure all live, i.e. the entire subject of #247.
         *
         * So each step leaves its own trace, flushed, and the last letter in
         * the log names the phase that did not return:
         *
         *   P  primary ma_device_init returned (or fell back) and create()
         *      handed back a handle   - printed BY create returning
         *   S  all 64 submits returned
         *   T  ame_audio_backend_destroy() returned
         *
         * stderr is UNBUFFERED, so these need no fflush - the previous comment
         * claimed flushing was load-bearing, which was wrong. The flush that
         * matters is on stdout (UT_CASE), not here.
         *
         * The letter is printed AFTER the call it names, so the absence of S is
         * "died inside submit", and the absence of T is "died inside destroy".
         * A crash inside create leaves only the round number, which is correct:
         * create never returned. */
        for (int round = 0; round < 50; round++) {
            fprintf(stderr, "r%d:", round);
            ame_audio_backend *be = ame_audio_backend_create(
                AME_AUDIO_BACKEND_MINIAUDIO, RATE, CH, 256); /* short
                    period: the callback wakes often around the destroy */
            if (!be) {
                fprintf(stderr, "C(silent)\n"
                        "  miniaudio not compiled in - skipped\n");
                break;
            }
            fprintf(stderr, "C ");
            static float buf[512 * CH];
            fill_pattern(buf, 512, round);
            for (int i = 0; i < 64; i++)
                (void)ame_audio_backend_submit(be, buf, 512);
            fprintf(stderr, "S ");
            ame_audio_backend_destroy(be);
            fprintf(stderr, "D\n");
        }
    }

    UT_CASE("miniaudio: buffer_frames sizes the RING, not the period");
    {
        ame_audio_backend *be = ame_audio_backend_create(
            AME_AUDIO_BACKEND_MINIAUDIO, RATE, CH, 65536);
        if (!be) {
            fprintf(stderr, "  miniaudio not compiled in - skipped\n");
        } else {
            /* the decoupling (#134 research): a 65536-frame request gives
             * DEEP BUFFERING (ring ~262144 frames) while the device period
             * stays clamped. The deep-accept count is deterministic; the
             * teardown time is PRINTED, not asserted - timing bounds cannot
             * span native and valgrind CI - but before the fix this destroy
             * waited a 1.36 s device period out. */
            static float buf[1024 * CH];
            fill_pattern(buf, 1024, 9);
            int accepted = 0;
            for (int i = 0; i < 200; i++) /* 204800 frames: only a ring
                                              sized from the request fits */
                accepted += ame_audio_backend_submit(be, buf, 1024) ? 1 : 0;
            UT_ASSERTF(accepted == 200,
                       "deep request accepted only %d/200 chunks", accepted);
            Uint64 t0 = SDL_GetPerformanceCounter();
            ame_audio_backend_destroy(be);
            fprintf(stderr, "  deep teardown: %.1f ms (period clamped)\n",
                    (double)(SDL_GetPerformanceCounter() - t0)
                        / (double)SDL_GetPerformanceFrequency() * 1e3);
        }
    }

    UT_CASE("live() distinguishes devices from discards");
    {
        /* the silent-handle contract's query (#134 review): false for the
         * dummy kind and NULL (deterministic), true only when submit()
         * reaches a running device. The device kinds print their status -
         * whether a runner has working audio is not the test's to assert. */
        UT_ASSERT(!ame_audio_backend_live(NULL));
        ame_audio_backend *d =
            ame_audio_backend_create(AME_AUDIO_BACKEND_DUMMY, RATE, CH, 0);
        UT_ASSERT(d != NULL && !ame_audio_backend_live(d));
        ame_audio_backend_destroy(d);
        for (int k = 0; k < 2; k++) {
            ame_audio_backend *be =
                ame_audio_backend_create(KINDS[k], RATE, CH, 1024);
            if (!be)
                continue;
            fprintf(stderr, "  %-8s live=%s\n", KIND_NAMES[k],
                    ame_audio_backend_live(be) ? "yes" : "no (silent)");
            if (strcmp(KIND_NAMES[k], "miniaudio") == 0)
                UT_ASSERTF(ame_audio_backend_live(be),
                           "miniaudio found no device at all - even the "
                           "null fallback is unavailable?");
            ame_audio_backend_destroy(be);
        }
    }

    UT_CASE("a huge buffer_frames request is REFUSED, not overflowed (#202)");
    {
        /* Two layers answer this, and both are correct:
         *  - the dispatcher bounds the request to 0..65536 frames, so a
         *    nonsensical one fails with INVALID_ARGUMENT before any backend
         *    multiplies it by 4 or opens a device;
         *  - a build WITHOUT miniaudio answers UNSUPPORTED instead.
         * Either way nothing is silently clamped into a giant allocation, and
         * nothing overflows uint32 in period * 4. The old form asserted
         * UNSUPPORTED only - which passed on trunk by coincidence, because
         * miniaudio happened not to be compiled into that build. */
        ame_audio_backend *be =
            ame_audio_backend_create(AME_AUDIO_BACKEND_MINIAUDIO, RATE, CH, INT_MAX);
        if (be) {
            /* compiled in AND accepted: the ring must still be sane */
            UT_ASSERT(submit_pattern(be));
            ame_audio_backend_destroy(be);
        } else {
            const ame_error_code e = ame_last_error_code();
            UT_ASSERTF(e == AME_ERR_INVALID_ARGUMENT || e == AME_ERR_UNSUPPORTED,
                       "huge request failed with an unhelpful code %d", (int)e);
        }
    }

    UT_CASE("audio_init_cap refuses to swap the ring under a live puller");
    {
        /* the #134 edge, now enforced: an APP-created sdl3 backend's
         * callback pulls audio_render (it may hold the command ring), so
         * audio_init_cap must refuse while one is live - and work again
         * after it is destroyed. SDL_AUDIO_DRIVER=dummy makes the open
         * succeed on runners; without a device the refusal path cannot be
         * exercised and the case degrades to a note. */
        SDL_SetHint(SDL_HINT_AUDIO_DRIVER, "dummy");
        audio_init(RATE, 2);
        ame_audio_backend *be =
            ame_audio_backend_create(AME_AUDIO_BACKEND_SDL3, RATE, CH, 0);
        if (!be) {
            fprintf(stderr, "  sdl3 not compiled in - skipped\n");
        } else if (!ame_audio_backend_live(be)) {
            fprintf(stderr, "  sdl3 device unavailable - refusal path "
                            "not exercised\n");
            ame_audio_backend_destroy(be);
        } else {
            UT_ASSERTF(!audio_init_cap(RATE, 2, 256),
                       "init_cap swapped the ring under a live puller");
            UT_ASSERT(ame_last_error_code() == AME_ERR_INVALID_ARGUMENT);
            UT_ASSERTF(audio_cmd_capacity() == AME_AUDIO_CMD_CAP,
                       "a refused init_cap must leave the ring as it was");
            ame_audio_backend_destroy(be);
            UT_ASSERTF(audio_init_cap(RATE, 2, 256),
                       "init_cap must work once the puller is gone: %s",
                       ame_last_error());
            UT_ASSERT(audio_cmd_capacity() == 256);
        }
    }

    UT_CASE("miniaudio: destroy() JOINS an in-flight callback (strict)");
    {
        /* Contract item 2, STRICT form: the gate holds the device data
         * callback inside itself; destroy() on another thread must not
         * return until the gate releases. If ma_device_uninit() ever
         * stopped joining the callback, destroy would complete early and
         * the assertion fires - the proof the black-box stress could only
         * approximate. */
        ame_audio_backend *be =
            ame_audio_backend_create(AME_AUDIO_BACKEND_MINIAUDIO, RATE, CH, 256);
        if (!be) {
            fprintf(stderr, "  miniaudio not compiled in - skipped\n");
        } else if (!ame_audio_backend_live(be)) {
            fprintf(stderr, "  no device - strict proof skipped\n");
            ame_audio_backend_destroy(be);
        } else {
            static quiesce_gate g;
            destroy_args a = { be, 0 };
            atomic_store(&g.state, 0);
            ame_audio_backend_set_test_gate(be, quiesce_gate_fn, &g);
            atomic_store(&g.state, 1); /* arm: the next period blocks */
            for (int i = 0; i < 2000 && atomic_load(&g.state) != 2; i++)
                SDL_Delay(1); /* bounded: ~2 s for the callback to arrive */
            if (atomic_load(&g.state) != 2) {
                fprintf(stderr, "  callback never reached the gate "
                                "(device idle?) - skipped\n");
                atomic_store(&g.state, 3);
                ame_audio_backend_destroy(be);
            } else {
                SDL_Thread *t = SDL_CreateThread(run_destroy, "au_destroy", &a);
                UT_ASSERT(t != NULL);
                SDL_Delay(100);
                UT_ASSERTF(!atomic_load(&a.done),
                           "destroy() returned while the callback was still "
                           "inside - ma_device_uninit() did not join");
                atomic_store(&g.state, 3); /* release the callback */
                SDL_WaitThread(t, NULL);
                UT_ASSERT(atomic_load(&a.done) == 1);
            }
        }
    }

    UT_CASE("web sink: submit -> host drain round-trips (no Emscripten)");
    {
        /* The web device sink is pure C over one exported function - so
         * the whole wasm audio path is verifiable natively: whatever the
         * host would do with the drained PCM, this test does. */
        ame_audio_backend *be =
            ame_audio_backend_create(AME_AUDIO_BACKEND_WEB, RATE, CH, 0);
        UT_ASSERT(be != NULL);
        static float in[256 * CH], out[512 * CH];
        fill_pattern(in, 256, 3);
        UT_ASSERT(ame_audio_backend_submit(be, in, 256));
        int got = ame_web_audio_drain(out, 256);
        UT_ASSERTF(got == 256, "drain returned %d of 256 frames", got);
        UT_ASSERT(memcmp(in, out, sizeof in) == 0); /* bit-identical */
        /* underrun: the host gets zeros, not stale samples */
        memset(out, 0x7f, sizeof out);
        got = ame_web_audio_drain(out, 512);
        UT_ASSERT(got == 0);
        for (int i = 0; i < 512 * CH; i++)
            UT_ASSERT(out[i] == 0.0f);
        /* one sink per process (#241 contract) */
        UT_ASSERT(ame_audio_backend_create(AME_AUDIO_BACKEND_WEB, RATE, CH, 0)
                  == NULL);
        UT_ASSERT(ame_last_error_code() == AME_ERR_ALREADY_INITIALIZED);
        ame_audio_backend_destroy(be);
    }

    UT_CASE("web sink: the ring is right for MULTI-CHANNEL too (#266)");
    {
        /* The mask bug was latent only because create() refused channels
         * other than 1-2; the web sink now accepts 1..8 and the ring must
         * hold for 6 too - the reviewer's sim showed 944/1200 samples
         * corrupted at 3ch with the old pow2(frames)*channels capacity.
         * This pins the invariant BEHAVIORALLY: an odd chunk-drain cadence
         * forces both wrap boundaries to be exercised. */
        const int CH6 = 6;
        ame_audio_backend *be =
            ame_audio_backend_create(AME_AUDIO_BACKEND_WEB, RATE, CH6, 0);
        UT_ASSERT(be != NULL);
        UT_ASSERT(ame_web_audio_channels() == CH6);
        enum { N = 1000 };
        static float in[N * 6], out[N * 6];
        for (int i = 0; i < N * CH6; i++)
            in[i] = (float)((i * 13) % 997);
        UT_ASSERT(ame_audio_backend_submit(be, in, N));
        /* drain in odd-sized pieces: with the old non-pow2 mask the index
         * wrap lands mid-sample-group and the tail corrupts */
        int got = 0;
        while (got < N) {
            static float piece[7 * 6];
            int n = ame_web_audio_drain(piece, 7);
            if (n <= 0)
                break;
            memcpy(out + got * CH6, piece, (size_t)n * CH6 * sizeof(float));
            got += n;
        }
        UT_ASSERTF(got == N, "drained %d of %d frames", got, N);
        UT_ASSERT(memcmp(in, out, (size_t)N * CH6 * sizeof(float)) == 0);
        ame_audio_backend_destroy(be);
    }

    UT_OK();
    return ut_done("test_audio_backend");
}
