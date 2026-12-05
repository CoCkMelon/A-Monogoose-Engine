/* tests — IME / text-input translation (docs/ime.txt).
 *
 * Headless by construction: the module under test never touches SDL, a window
 * or an IME, so every producer's unit convention can be checked on one
 * machine. The PRODUCER MATRIX is the point of the suite - Wayland, X11/XIM,
 * macOS, IBus and Fcitx report a codepoint index, Windows reports UTF-16
 * code units, and the SAME visual caret position needs DIFFERENT numbers on
 * those two conventions.
 *
 * The concurrency part is NOT a soak. The owner asked for "targeted unit
 * tests exercising thread interleavings at every step of the atomic state
 * transition", and a clean stress run proves only the absence of an observed
 * failure. The suite therefore drives the module through named hook points,
 * stops a thread at a chosen step, and asserts what the other thread sees.
 */

#include "utest.h"
#include <ame/ame.h>
#include <ame/input.h>

/* SDL's thread API, not pthreads: the repo's other concurrency
 * tests (tests/test_error.c, tests/test_input.c) use SDL_CreateThread,
 * and native Windows clang has no <pthread.h> at all. */
#include <SDL3/SDL_thread.h>
#include <SDL3/SDL_timer.h>
#include <stdatomic.h>
#include <string.h>

#if defined(AME_IME_TEST)
/* Test-only: the role indices, so the permutation invariant can be asserted
 * directly instead of inferred from behaviour. */
void ame_ime_test_roles(unsigned *ready, unsigned *consumed, unsigned *write);

/* Test-only: the deterministic interleaving hooks. */
typedef enum {
    AME_IME_HOOK_PUBLISH_AFTER_WRITE = 0,
    AME_IME_HOOK_PUBLISH_AFTER_CAS,
    AME_IME_HOOK_ACQUIRE_BEFORE_CAS,
    AME_IME_HOOK_ACQUIRE_AFTER_CAS,
    AME_IME_HOOK_ACQUIRE_BEFORE_COPY,
    AME_IME_HOOK_POLL_AFTER_LOAD,
    AME_IME_HOOK_COUNT
} ame_ime_hook_point;

typedef int (*ame_ime_hook_fn)(ame_ime_hook_point pt, int thread_id, void *ud);
void ame_ime_set_hook(ame_ime_hook_fn fn, void *ud);
#endif

/* The emoji U+1F600: 4 bytes in UTF-8, TWO UTF-16 code units, ONE codepoint.
 * It is the smallest character that separates the two conventions. */
#define EMOJI "\xF0\x9F\x98\x80"

/* --- producer matrix: the same text, each producer's own units ------------- */

static int test_producer_matrix(void) {
    /* "a" + emoji + "b": 6 bytes. Codepoints: a=0, emoji=1, b=2.
     * UTF-16 units: a=0, emoji=1..2, b=3. */
    const char *s = "a" EMOJI "b";

    UT_CASE("all six producers are named, and five share one convention");
    {
        /* The five character-counting producers must produce IDENTICAL
         * results - the caret after the emoji is byte 5 in all of them. */
        const ame_ime_backend cp_producers[] = {
            AME_IME_BACKEND_WAYLAND,
            AME_IME_BACKEND_X11_XIM,
            AME_IME_BACKEND_COCOA,
            AME_IME_BACKEND_IBUS,
            AME_IME_BACKEND_FCITX,
        };
        for (size_t i = 0; i < sizeof cp_producers / sizeof cp_producers[0]; i++) {
            in_ime_reset();
            /* codepoint index 2 == after the emoji */
            in_on_ime_preedit(s, 2, -1, cp_producers[i]);
            char buf[64]; int cur = 0, sel = 0;
            UT_ASSERTF(in_ime_composition(buf, sizeof buf, &cur, &sel),
                       "producer %d did not publish", (int)cp_producers[i]);
            UT_ASSERTF(!strcmp(buf, s), "producer %d text", (int)cp_producers[i]);
            UT_ASSERTF(cur == 5, "producer %d cursor %d (want 5)",
                       (int)cp_producers[i], cur);
            UT_ASSERTF(sel == -1, "producer %d sel %d (want -1)",
                       (int)cp_producers[i], sel);
        }
    }

    UT_CASE("Windows needs a different number for the same caret");
    {
        in_ime_reset();
        /* The caret after the emoji is UTF-16 unit 3, not codepoint 2. */
        in_on_ime_preedit(s, 3, -1, AME_IME_BACKEND_WINDOWS);
        char buf[64]; int cur = 0, sel = 0;
        UT_ASSERT(in_ime_composition(buf, sizeof buf, &cur, &sel));
        UT_ASSERT(cur == 5);

        /* The codepoint-indexed translation would have said 2 -> byte 1,
         * which is the START of the emoji: the caret would sit one glyph
         * early. This is the bug the whole backend split exists to stop. */
        in_ime_reset();
        in_on_ime_preedit(s, 2, -1, AME_IME_BACKEND_WAYLAND);
        UT_ASSERT(in_ime_composition(buf, sizeof buf, &cur, &sel));
        UT_ASSERT(cur == 5);
    }

    UT_CASE("Windows: a cursor inside a surrogate pair snaps to the char");
    {
        in_ime_reset();
        /* Unit 2 is the low half of the emoji's pair: it names no character,
         * so it snaps to the character's start (byte 1). */
        in_on_ime_preedit(s, 2, -1, AME_IME_BACKEND_WINDOWS);
        char buf[64]; int cur = 0, sel = 0;
        UT_ASSERT(in_ime_composition(buf, sizeof buf, &cur, &sel));
        UT_ASSERT(cur == 1);
    }

    UT_CASE("the owner's multi-byte example: 日本語 cursor after char 2");
    {
        /* From the contract thread: a multi-byte preedit where the cursor is
         * after a non-ASCII character. Three 3-byte characters: a cursor
         * after the second is byte 6, NOT the codepoint index 2. */
        in_ime_reset();
        in_on_ime_preedit("日本語", 2, -1, AME_IME_BACKEND_WAYLAND);
        char buf[64]; int cur = 0, sel = 0;
        UT_ASSERT(in_ime_composition(buf, sizeof buf, &cur, &sel));
        UT_ASSERT(!strcmp(buf, "日本語"));
        UT_ASSERT(cur == 6);
    }

    UT_CASE("selection length converts in the producer's units");
    {
        in_ime_reset();
        /* "abc": select codepoints 1..3 -> bytes 1..3. */
        in_on_ime_preedit("abc", 1, 2, AME_IME_BACKEND_WAYLAND);
        char buf[64]; int cur = 0, sel = 0;
        UT_ASSERT(in_ime_composition(buf, sizeof buf, &cur, &sel));
        UT_ASSERT(cur == 1);
        UT_ASSERT(sel == 2);

        /* The same selection in UTF-16 units on a non-BMP string: the emoji
         * is two units, so units 1..3 cover the emoji only - 4 bytes. */
        in_ime_reset();
        in_on_ime_preedit(s, 1, 2, AME_IME_BACKEND_WINDOWS);
        UT_ASSERT(in_ime_composition(buf, sizeof buf, &cur, &sel));
        UT_ASSERT(cur == 1);
        UT_ASSERT(sel == 4);
    }
    return 0;
}

/* --- sentinels ------------------------------------------------------------- */

static int test_sentinels(void) {
    UT_CASE("no cursor: start < 0 passes through as -1");
    {
        in_ime_reset();
        in_on_ime_preedit("abc", -1, -1, AME_IME_BACKEND_WAYLAND);
        char buf[64]; int cur = 0, sel = 0;
        UT_ASSERT(in_ime_composition(buf, sizeof buf, &cur, &sel));
        UT_ASSERT(!strcmp(buf, "abc"));
        UT_ASSERT(cur == -1);
        UT_ASSERT(sel == -1);
    }
    UT_CASE("cursor, no selection: length < 0 passes through as -1");
    {
        in_ime_reset();
        in_on_ime_preedit("abc", 1, -1, AME_IME_BACKEND_WAYLAND);
        char buf[64]; int cur = 0, sel = 0;
        UT_ASSERT(in_ime_composition(buf, sizeof buf, &cur, &sel));
        UT_ASSERT(cur == 1);
        UT_ASSERT(sel == -1);
    }
    UT_CASE("a -1 sentinel is never run through offset maths");
    {
        /* IBus sends (text, -1, -1) when there is no cursor at all, and
         * (text, pos, -1) when there is a cursor but no selection. If the
         * conversion ran on -1 it would produce a nonsense offset - and the
         * owner's review specifically flagged "an accidental conversion of
         * negative counts". */
        in_ime_reset();
        in_on_ime_preedit("abc", -1, -1, AME_IME_BACKEND_IBUS);
        char buf[64]; int cur = 99, sel = 99;
        UT_ASSERT(in_ime_composition(buf, sizeof buf, &cur, &sel));
        UT_ASSERT(cur == -1 && sel == -1);
    }
    UT_CASE("a valid cursor with a -1 length keeps BOTH sentinels apart");
    {
        in_ime_reset();
        in_on_ime_preedit("abc", 1, -1, AME_IME_BACKEND_IBUS);
        char buf[64]; int cur = 99, sel = 99;
        UT_ASSERT(in_ime_composition(buf, sizeof buf, &cur, &sel));
        UT_ASSERT(cur == 1);      /* the cursor survived */
        UT_ASSERT(sel == -1);     /* the length is still "no selection" */
    }
    return 0;
}

/* The length of the first codepoint in s[0..n), or 0 when the sequence is
 * incomplete or invalid. Used by the capacity sweep to prove that every
 * poll hands back WHOLE codepoints: a poll that split one would still
 * concatenate to the original bytes, so only this check can see it. */
static int ime_test_step(const unsigned char *s, size_t n) {
    if (n == 0)
        return 0;
    if (s[0] < 0x80u)
        return 1;
    if (s[0] >= 0xC2u && s[0] <= 0xDFu)
        return (n >= 2 && (s[1] & 0xC0u) == 0x80u) ? 2 : 0;
    if (s[0] >= 0xE0u && s[0] <= 0xEFu)
        return (n >= 3 && (s[1] & 0xC0u) == 0x80u && (s[2] & 0xC0u) == 0x80u) ? 3 : 0;
    if (s[0] >= 0xF0u && s[0] <= 0xF4u)
        return (n >= 4 && (s[1] & 0xC0u) == 0x80u && (s[2] & 0xC0u) == 0x80u &&
                (s[3] & 0xC0u) == 0x80u) ? 4 : 0;
    return 0;
}

/* --- strict validation and the reject policy ------------------------------ */

static int test_malformed(void) {
    UT_CASE("malformed preedit is REJECTED, last good one survives");
    {
        in_ime_reset();
        in_on_ime_preedit("good", 1, -1, AME_IME_BACKEND_WAYLAND);
        char buf[64]; int cur = 0, sel = 0;
        UT_ASSERT(in_ime_composition(buf, sizeof buf, &cur, &sel));
        UT_ASSERT(!strcmp(buf, "good"));

        /* One case per CHECK in the strict decoder. Every branch of
         * ime_decode_strict is pinned, so relaxing any single check -
         * a continuation byte, an overlong bound, a surrogate half, a
         * truncated tail, an out-of-range codepoint - fails here. */
        in_on_ime_preedit("\x80", 0, -1, AME_IME_BACKEND_WAYLAND);       /* lone continuation byte */
        in_on_ime_preedit("\xC0\xAF", 0, -1, AME_IME_BACKEND_WAYLAND);   /* overlong 2-byte */
        in_on_ime_preedit("\xC2", 0, -1, AME_IME_BACKEND_WAYLAND);        /* truncated 2-byte */
        in_on_ime_preedit("\xC2\x41", 0, -1, AME_IME_BACKEND_WAYLAND);   /* 2-byte, bad continuation */
        in_on_ime_preedit("\xE0\x80\x80", 0, -1, AME_IME_BACKEND_WAYLAND);   /* overlong 3-byte (E0) */
        in_on_ime_preedit("\xE1\x28\x80", 0, -1, AME_IME_BACKEND_WAYLAND);   /* 3-byte, bad 2nd byte */
        in_on_ime_preedit("\xE1\x80\x28", 0, -1, AME_IME_BACKEND_WAYLAND);   /* 3-byte, bad 3rd byte */
        in_on_ime_preedit("\xED\xA0\x80", 0, -1, AME_IME_BACKEND_WAYLAND);   /* surrogate half */
        in_on_ime_preedit("\xE2\x82", 0, -1, AME_IME_BACKEND_WAYLAND);   /* truncated 3-byte */
        in_on_ime_preedit("\xF0\x80\x80\x80", 0, -1, AME_IME_BACKEND_WAYLAND);   /* overlong 4-byte (F0) */
        in_on_ime_preedit("\xF1\x28\x80\x80", 0, -1, AME_IME_BACKEND_WAYLAND);   /* 4-byte, bad 2nd byte */
        in_on_ime_preedit("\xF1\x80\x28\x80", 0, -1, AME_IME_BACKEND_WAYLAND);   /* 4-byte, bad 3rd byte */
        in_on_ime_preedit("\xF1\x80\x80\x28", 0, -1, AME_IME_BACKEND_WAYLAND);   /* 4-byte, bad 4th byte */
        in_on_ime_preedit("\xF4\x90\x80\x80", 0, -1, AME_IME_BACKEND_WAYLAND);   /* above U+10FFFF */
        in_on_ime_preedit("\xF5\x80\x80\x80", 0, -1, AME_IME_BACKEND_WAYLAND);   /* lead byte above F4 */
        in_on_ime_preedit("\xF0\x90\x80", 0, -1, AME_IME_BACKEND_WAYLAND);   /* truncated 4-byte */

        /* The preedit is UNCHANGED: the malformed updates were dropped. */
        UT_ASSERT(!in_ime_composition(buf, sizeof buf, &cur, &sel));
        UT_ASSERT(!strcmp(buf, "good"));
        UT_ASSERT(cur == 1);
        UT_ASSERT(in_ime_rejected() == 16);
    }

    UT_CASE("a valid codepoint next to a bad one is still rejected whole");
    {
        /* The decoder must not stop at the first bad byte and accept the
         * valid PREFIX: "ok" followed by a malformed byte is malformed as
         * a whole, and accepting the prefix would silently DROP the
         * producer's text. */
        in_ime_reset();
        in_on_ime_preedit("ok", 1, -1, AME_IME_BACKEND_WAYLAND);
        in_on_ime_preedit("ok\xC2\x41", 0, -1, AME_IME_BACKEND_WAYLAND);
        char buf[64]; int cur = 0, sel = 0;
        UT_ASSERT(in_ime_composition(buf, sizeof buf, &cur, &sel));
        UT_ASSERT(!strcmp(buf, "ok"));     /* the valid prefix was NOT adopted */
        UT_ASSERT(in_ime_rejected() == 1);
    }

    UT_CASE("malformed committed text is rejected too");
    {
        in_ime_reset();
        in_on_ime_commit("\xC0\xAF");
        char buf[64];
        UT_ASSERT(in_text_poll(buf, sizeof buf) == 0);
        UT_ASSERT(in_ime_rejected() == 1);
    }

    UT_CASE("a malformed preedit does not advance the publication counter");
    {
        in_ime_reset();
        uint64_t s0 = in_ime_seq();
        in_on_ime_preedit("\x80", 0, -1, AME_IME_BACKEND_WAYLAND);
        UT_ASSERT(in_ime_seq() == s0);
    }
    return 0;
}

/* --- truncation ------------------------------------------------------------ */

static int test_truncation(void) {
    UT_CASE("a preedit too long is cut at a codepoint boundary");
    {
        in_ime_reset();
        /* 400 x 3-byte characters = 1200 bytes, over the 1023-byte slot. */
        char big[1300];
        for (int i = 0; i < 400; i++)
            memcpy(big + i * 3, "\xE2\x98\x83", 3);   /* U+2603 snowman */
        big[1200] = '\0';
        in_on_ime_preedit(big, 400, -1, AME_IME_BACKEND_WAYLAND);
        char buf[4096]; int cur = 0, sel = 0;
        UT_ASSERT(in_ime_composition(buf, sizeof buf, &cur, &sel));
        size_t n = strlen(buf);
        UT_ASSERT(n <= 1023);
        UT_ASSERT(n % 3 == 0);            /* whole codepoints only */
        UT_ASSERT(cur == (int)n);         /* the cursor is clamped into it */
    }
    UT_CASE("committed text is never split mid-codepoint");
    {
        in_ime_reset();
        in_on_ime_commit("\xE2\x98\x83\xE2\x98\x83");    /* two snowmen */
        char small[4];                   /* room for 3 bytes + NUL */
        int got = in_text_poll(small, sizeof small);
        UT_ASSERT(got == 3);             /* exactly one snowman fits */
        UT_ASSERT(!strcmp(small, "\xE2\x98\x83"));
        char rest[16];
        got = in_text_poll(rest, sizeof rest);
        UT_ASSERT(got == 3);
        UT_ASSERT(!strcmp(rest, "\xE2\x98\x83"));
    }
    UT_CASE("committed text is whole codepoints at EVERY output capacity");
    {
        /* The same sweep as the preedit below, but for the COMMITTED path.
         * A poll that split a codepoint would still concatenate to the
         * original bytes, so the check that matters is PER POLL: every
         * poll must hand back whole codepoints only. A byte-count drain
         * would return 3 bytes of a 2-byte-then-3-byte string and leave a
         * half-emitted sequence in the caller's buffer. */
        const char *mixed = "\xC3\xA9"          /* U+00E9, 2 bytes */
                           "\xE2\x98\x83"      /* U+2603, 3 bytes */
                           "\xF0\x9F\x98\x80";  /* U+1F600, 4 bytes */
        for (size_t cap = 1; cap <= 16; cap++) {
            in_ime_reset();
            in_on_ime_commit(mixed);
            char acc[64];
            size_t accn = 0;
            for (;;) {
                char one[16];
                int n = in_text_poll(one, cap);
                if (n < 0) {
                    /* The buffer is too small for the next codepoint. The
                     * return says how big it must be, and the text is NOT
                     * consumed - so a buffer that big makes progress. */
                    int need = -n;
                    UT_ASSERTF(need >= 2 && need <= 5,
                               "cap %zu: reported a required capacity of %d, "
                               "which is not a codepoint plus a NUL", cap, need);
                    UT_ASSERTF(need > (int)cap,
                               "cap %zu: reported a required capacity of %d, "
                               "which the buffer already has", cap, need);
                    char bigger[16];
                    int m = in_text_poll(bigger, (size_t)need);
                    UT_ASSERTF(m > 0,
                               "cap %zu: polling with the reported capacity "
                               "%d still returned %d", cap, need, m);
                    size_t walked0 = 0;
                    while (walked0 < (size_t)m) {
                        int w0 = ime_test_step((const unsigned char *)bigger + walked0,
                                               (size_t)m - walked0);
                        UT_ASSERTF(w0 > 0, "cap %zu: partial codepoint after resize", cap);
                        if (w0 <= 0) break;
                        walked0 += (size_t)w0;
                    }
                    UT_ASSERTF(walked0 == (size_t)m, "cap %zu: partial codepoint after resize", cap);
                    UT_ASSERTF(accn + (size_t)m < sizeof acc, "accumulator overflow");
                    memcpy(acc + accn, bigger, (size_t)m);
                    accn += (size_t)m;
                    continue;
                }
                if (n == 0)
                    break;
                size_t walked = 0;
                while (walked < (size_t)n) {
                    int w = ime_test_step((const unsigned char *)one + walked,
                                          (size_t)n - walked);
                    UT_ASSERTF(w > 0,
                               "cap %zu: a poll returned a PARTIAL codepoint "
                               "at byte %zu of %d", cap, walked, n);
                    if (w <= 0)
                        break;
                    walked += (size_t)w;
                }
                UT_ASSERTF(walked == (size_t)n,
                           "cap %zu: poll returned %d bytes, which is not "
                           "whole codepoints", cap, n);
                UT_ASSERTF(accn + (size_t)n < sizeof acc, "accumulator overflow");
                memcpy(acc + accn, one, (size_t)n);
                accn += (size_t)n;
            }
            UT_ASSERTF(accn == 9, "cap %zu: drained %zu bytes, want 9", cap, accn);
            UT_ASSERTF(!memcmp(acc, mixed, 9),
                       "cap %zu: the drained text differs from what was committed", cap);
        }
    }
    UT_CASE("a buffer too small for one codepoint reports the size it needs");
    {
        /* The stall this closes: a 3-byte buffer asked for a 3-byte
         * codepoint. Reporting 0 ("nothing pending") would leave the text
         * in the queue forever with no way for the caller to know. */
        in_ime_reset();
        in_on_ime_commit("\xE2\x98\x83");       /* one 3-byte snowman */
        char small[3];                             /* room for 2 bytes */
        int n = in_text_poll(small, sizeof small);
        UT_ASSERT(n == -4);                       /* 3 bytes + the NUL */
        /* Nothing was consumed: the same text is still there. */
        char big[16];
        int m = in_text_poll(big, sizeof big);
        UT_ASSERT(m == 3);
        UT_ASSERT(!strcmp(big, "\xE2\x98\x83"));
    }
    UT_CASE("every output capacity across 2/3/4-byte characters");
    {
        /* The owner's review asked for exactly this: "Test every output
         * capacity across 2/3/4-byte characters; reserve NUL space and
         * report required length or truncation explicitly." */
        in_ime_reset();
        const char *mixed = "\xC3\xA9"          /* U+00E9, 2 bytes */
                           "\xE2\x98\x83"      /* U+2603, 3 bytes */
                           "\xF0\x9F\x98\x80";  /* U+1F600, 4 bytes */
        for (size_t cap = 1; cap <= 16; cap++) {
            in_ime_reset();
            in_on_ime_preedit(mixed, 3, -1, AME_IME_BACKEND_WAYLAND);
            char buf[16]; int cur = 0, sel = 0;
            UT_ASSERT(in_ime_composition(buf, cap, &cur, &sel));
            size_t n = strlen(buf);
            UT_ASSERTF(n < cap, "cap %zu: wrote %zu bytes plus a NUL", cap, n);
            /* The bytes are whole codepoints, in order, with no partial. */
            size_t want = 0;
            if (cap > 2) want = 2;
            if (cap > 5) want = 5;
            if (cap > 9) want = 9;
            UT_ASSERTF(n == want, "cap %zu: got %zu bytes, want %zu", cap, n, want);
        }
    }
    return 0;
}

/* --- the atomic handover --------------------------------------------------- */

static int test_atomic_protocol(void) {
    UT_CASE("a poll with no new publish reports unchanged");
    {
        in_ime_reset();
        in_on_ime_preedit("one", 0, -1, AME_IME_BACKEND_WAYLAND);
        char buf[64]; int cur = 0, sel = 0;
        UT_ASSERT(in_ime_composition(buf, sizeof buf, &cur, &sel));   /* updated */
        UT_ASSERT(!strcmp(buf, "one"));
        /* No new publish: the lease is kept, so the SAME preedit comes back
         * and the call reports "not updated". */
        UT_ASSERT(!in_ime_composition(buf, sizeof buf, &cur, &sel));
        UT_ASSERT(!strcmp(buf, "one"));
        UT_ASSERT(!in_ime_composition(buf, sizeof buf, &cur, &sel));
        UT_ASSERT(!strcmp(buf, "one"));
    }

    UT_CASE("a new publish is reported as updated");
    {
        in_ime_reset();
        in_on_ime_preedit("one", 0, -1, AME_IME_BACKEND_WAYLAND);
        char buf[64]; int cur = 0, sel = 0;
        UT_ASSERT(in_ime_composition(buf, sizeof buf, &cur, &sel));
        in_on_ime_preedit("two", 0, -1, AME_IME_BACKEND_WAYLAND);
        UT_ASSERT(in_ime_composition(buf, sizeof buf, &cur, &sel));
        UT_ASSERT(!strcmp(buf, "two"));
    }

    UT_CASE("the publication counter is monotonic");
    {
        in_ime_reset();
        uint64_t s0 = in_ime_seq();
        in_on_ime_preedit("a", 0, -1, AME_IME_BACKEND_WAYLAND);
        in_on_ime_preedit("b", 0, -1, AME_IME_BACKEND_WAYLAND);
        in_on_ime_preedit("c", 0, -1, AME_IME_BACKEND_WAYLAND);
        UT_ASSERT(in_ime_seq() == s0 + 3);
    }

    UT_CASE("the roles are always a permutation of the three slots");
    {
        /* The invariant that makes the handover safe: {ready, consumed, write}
         * is a permutation of {0,1,2} at every step, so the producer's write
         * target is never the slot the consumer holds. */
        in_ime_reset();
        unsigned r = 0, c = 0, w = 0;
        ame_ime_test_roles(&r, &c, &w);
        UT_ASSERT(r != c && r != w && c != w);
        for (int i = 0; i < 20; i++) {
            char tmp[32];
            snprintf(tmp, sizeof tmp, "publish-%d", i);
            in_on_ime_preedit(tmp, 0, -1, AME_IME_BACKEND_WAYLAND);
            ame_ime_test_roles(&r, &c, &w);
            UT_ASSERT(r <= 2 && c <= 2 && w <= 2);
            UT_ASSERT(r != c && r != w && c != w);
            char buf[64]; int cur = 0, sel = 0;
            (void)in_ime_composition(buf, sizeof buf, &cur, &sel);
            ame_ime_test_roles(&r, &c, &w);
            UT_ASSERT(r != c && r != w && c != w);
        }
    }
    return 0;
}

/* --- deterministic interleavings ------------------------------------------- */

#if defined(AME_IME_TEST)

/* A hook that stops the thread at a chosen point until the test releases
 * it. The test names the point, the thread and how many times to stop. */
typedef struct {
    ame_ime_hook_point point;
    int                thread_id;   /* 0 = producer, 1 = consumer */
    int                stop_count;  /* how many times to stop */
    int                hits;        /* how many times we stopped */
    _Atomic int        released;    /* the test sets this to resume */
    _Atomic int        arrived;     /* the stopped thread sets this */
} gate;

static int gate_hook(ame_ime_hook_point pt, int thread_id, void *ud) {
    gate *g = (gate *)ud;
    if (pt != g->point || thread_id != g->thread_id)
        return 0;
    if (g->hits >= g->stop_count)
        return 0;
    g->hits++;
    atomic_store_explicit(&g->arrived, 1, memory_order_release);
    while (!atomic_load_explicit(&g->released, memory_order_acquire))
        ;   /* spin: the test owns the schedule */
    return 0;
}

static void gate_arm(gate *g, ame_ime_hook_point pt, int tid, int count) {
    g->point = pt;
    g->thread_id = tid;
    g->stop_count = count;
    g->hits = 0;
    atomic_store_explicit(&g->released, 0, memory_order_relaxed);
    atomic_store_explicit(&g->arrived, 0, memory_order_relaxed);
    ame_ime_set_hook(gate_hook, g);
}

static void gate_release(gate *g) {
    atomic_store_explicit(&g->released, 1, memory_order_release);
}

static void gate_disarm(void) {
    ame_ime_set_hook(NULL, NULL);
}

/* The consumer thread for the load-then-publish interleaving. */
struct helper {
    char buf[64];
    int cur, sel;
    int updated;
};

static int consumer_thread(void *ud) {
    struct helper *hh = (struct helper *)ud;
    hh->updated = in_ime_composition(hh->buf, sizeof hh->buf,
                                     &hh->cur, &hh->sel) ? 1 : 0;
    return 0;
}

/* The consumer thread for the text-queue poll. */
struct helper_poll {
    char buf[64];
    int got;
};

static int poll_thread(void *ud) {
    struct helper_poll *hp = (struct helper_poll *)ud;
    hp->got = in_text_poll(hp->buf, sizeof hp->buf);
    return 0;
}

static int test_interleavings(void) {
    UT_CASE("the producer cannot reuse the slot the consumer holds");
    {
        /* THE LAP. The consumer acquires slot A and is stopped BEFORE its
         * copy. The producer then publishes twice - each publish must land
         * in a slot that is NOT A. When the consumer resumes, A must still
         * hold its original payload, whole. This is the interleaving the
         * owner asked for by name: "consumer acquires buffer A and starts
         * copying; producer fills/publishes B, then sees A as inactive and
         * overwrites A before the consumer finishes." */
        in_ime_reset();
        in_on_ime_preedit("AAA", 0, -1, AME_IME_BACKEND_WAYLAND);

        gate g;
        gate_arm(&g, AME_IME_HOOK_ACQUIRE_BEFORE_COPY, 1, 1);

        struct helper h;
        memset(&h, 0, sizeof h);
        SDL_Thread *th = SDL_CreateThread(consumer_thread, "ime-consumer", &h);
        UT_ASSERT(th != NULL);
        /* Wait for the consumer to stop at the hook, holding its slot. */
        while (!atomic_load_explicit(&g.arrived, memory_order_acquire))
            ;

        /* The producer runs twice while the consumer is frozen. */
        in_on_ime_preedit("BBB", 0, -1, AME_IME_BACKEND_WAYLAND);
        in_on_ime_preedit("CCC", 0, -1, AME_IME_BACKEND_WAYLAND);

        /* The roles are still a permutation, so the producer's write slot
         * cannot have been the consumer's slot. */
        unsigned r = 0, c = 0, w = 0;
        ame_ime_test_roles(&r, &c, &w);
        UT_ASSERT(r != c && r != w && c != w);

        gate_release(&g);
        int tstatus = 0;
        SDL_WaitThread(th, &tstatus);
        gate_disarm();

        /* The consumer resumes and its copy is intact - and it is the
         * ORIGINAL text, because the acquire had already claimed it. */
        UT_ASSERT(h.updated);
        UT_ASSERT(!strcmp(h.buf, "AAA"));
    }

    UT_CASE("a publish between the consumer's load and its claim is seen");
    {
        /* The consumer has LOADED the state but has not yet claimed a slot.
         * A publish lands in that window. The consumer's CAS must fail and
         * retry, and it must end up with the NEW text - never a mix. */
        in_ime_reset();
        in_on_ime_preedit("first", 0, -1, AME_IME_BACKEND_WAYLAND);

        gate g;
        gate_arm(&g, AME_IME_HOOK_ACQUIRE_BEFORE_CAS, 1, 1);

        /* The consumer's thread is the MAIN thread here, so the hook would
         * deadlock. Use a helper thread for the consumer instead. */
        struct helper h;
        memset(&h, 0, sizeof h);

        SDL_Thread *th = SDL_CreateThread(consumer_thread, "ime-consumer", &h);
        UT_ASSERT(th != NULL);
        /* Wait for the consumer to stop at the hook. */
        while (!atomic_load_explicit(&g.arrived, memory_order_acquire))
            ;
        /* Publish while the consumer is frozen between load and CAS. */
        in_on_ime_preedit("second", 0, -1, AME_IME_BACKEND_WAYLAND);
        gate_release(&g);
        int tstatus = 0;
        SDL_WaitThread(th, &tstatus);
        gate_disarm();

        UT_ASSERT(h.updated);
        UT_ASSERT(!strcmp(h.buf, "second"));
        UT_ASSERT(h.cur == 0);
    }

    UT_CASE("a clear that lands mid-poll is not lost");
    {
        /* THE OWNERSHIP CASE. The consumer has loaded the queue's tail and
         * head; a focus-loss clear arrives in that window.
         *
         * If the producer wrote the consumer's tail directly, the consumer
         * would then OVERWRITE that write with its own stale local value
         * when it advances - and the clear would silently do nothing, so
         * text the focus loss was supposed to discard would still be
         * delivered. With the watermark, the consumer sees the generation
         * change and drains to the published mark itself.
         *
         * This is exactly the hazard the owner named: "Focus-loss 'clear the
         * queue' must not let the producer write the consumer-owned read
         * index." */
        in_ime_reset();
        in_on_ime_commit("A");

        gate g;
        gate_arm(&g, AME_IME_HOOK_POLL_AFTER_LOAD, 1, 1);

        struct helper_poll {
            char buf[64];
            int got;
        };
        struct helper_poll hp;
        memset(&hp, 0, sizeof hp);
        SDL_Thread *th = SDL_CreateThread(poll_thread, "ime-poll", &hp);
        UT_ASSERT(th != NULL);
        while (!atomic_load_explicit(&g.arrived, memory_order_acquire))
            ;
        /* The clear lands while the consumer is frozen with a stale tail. */
        in_on_ime_focus_lost();
        gate_release(&g);
        int tstatus = 0;
        SDL_WaitThread(th, &tstatus);
        gate_disarm();

        /* The clear was NOT lost: the pending text is gone. */
        UT_ASSERTF(hp.got == 0, "the clear was lost: %d bytes delivered", hp.got);
    }

    UT_CASE("an empty read is harmless and changes nothing");
    {
        in_ime_reset();
        char buf[64]; int cur = 99, sel = 99;
        UT_ASSERT(!in_ime_composition(buf, sizeof buf, &cur, &sel));
        UT_ASSERT(buf[0] == '\0');
        UT_ASSERT(cur == -1);
        UT_ASSERT(sel == -1);
        /* The roles are still a permutation after an empty read. */
        unsigned r = 0, c = 0, w = 0;
        ame_ime_test_roles(&r, &c, &w);
        UT_ASSERT(r != c && r != w && c != w);
    }
    return 0;
}
#endif /* AME_IME_TEST */

/* --- threaded stress -------------------------------------------------------- */

#define TEAR_LEN 64

static _Atomic bool g_producer_done;
/* The tear handshake: the producer must not start publishing until the
 * consumer is IN its polling loop. Without it the test assumed a scheduling
 * order, not a property - see test_threaded_handover. */
static _Atomic bool g_consumer_in;

/* The producer publishes a payload that is ALL 'A' or ALL 'B'. If the
 * consumer ever sees a buffer that mixes the two, it read a slot while the
 * producer was writing it - which is exactly the hazard the three-slot
 * permutation exists to prevent. */
static int tear_producer(void *arg) {
    (void)arg;
    char payload[TEAR_LEN + 1];
    /* Wait for the consumer to be inside its polling loop before producing:
     * the interleaving under test needs overlap, and overlap must not depend
     * on which thread the scheduler happens to run first. */
    while (!atomic_load_explicit(&g_consumer_in, memory_order_acquire))
        SDL_Delay(0);
    for (int i = 0; i < 200000; i++) {
        memset(payload, (i & 1) ? 'B' : 'A', TEAR_LEN);
        payload[TEAR_LEN] = '\0';
        in_on_ime_preedit(payload, 0, -1, AME_IME_BACKEND_WAYLAND);
    }
    atomic_store_explicit(&g_producer_done, true, memory_order_release);
    return 0;
}

static int test_threaded_handover(void) {
    UT_CASE("a concurrent producer never tears the consumer's buffer");
    {
        in_ime_reset();
        atomic_store_explicit(&g_producer_done, false, memory_order_relaxed);
        atomic_store_explicit(&g_consumer_in, false, memory_order_relaxed);
        SDL_Thread *th = SDL_CreateThread(tear_producer, "ime-tear", NULL);
        UT_ASSERT(th != NULL);
        char buf[256];
        int cur = 0, sel = 0;
        int polls = 0;
        /* The first poll runs BEFORE the producer is released, so the loop
         * body provably executes at least once. The old `while (!done)` +
         * `polls > 0` pair asserted a SCHEDULING ORDER: if the producer
         * finished all 200000 publishes before the consumer's first check
         * (seen on CI under valgrind on a steal-heavy runner:
         * "test_ime.c:754: assert failed: polls > 0", run 47539491982), the
         * test failed with no torn buffer involved. polls > 0 is now true by
         * construction; the tear checks still run for as long as the
         * producer keeps publishing. */
        if (in_ime_composition(buf, sizeof buf, &cur, &sel)) {
            size_t n = strlen(buf);
            UT_ASSERTF(n == TEAR_LEN, "torn length %zu (expected %d)",
                       n, TEAR_LEN);
            for (size_t i = 1; i < n; i++)
                UT_ASSERTF(buf[i] == buf[0],
                           "TORN payload at %zu: %c vs %c", i, buf[i], buf[0]);
        }
        polls++;
        atomic_store_explicit(&g_consumer_in, true, memory_order_release);
        while (!atomic_load_explicit(&g_producer_done, memory_order_acquire)) {
            if (in_ime_composition(buf, sizeof buf, &cur, &sel)) {
                size_t n = strlen(buf);
                UT_ASSERTF(n == TEAR_LEN, "torn length %zu (expected %d)",
                           n, TEAR_LEN);
                for (size_t i = 1; i < n; i++)
                    UT_ASSERTF(buf[i] == buf[0],
                               "TORN payload at %zu: %c vs %c", i, buf[i], buf[0]);
            }
            polls++;
        }
        int tstatus = 0;
        SDL_WaitThread(th, &tstatus);
        UT_ASSERT(polls > 0);
    }
    return 0;
}

/* The schedule the valgrind CI job hit, made deterministic.
 *
 * The CI job was red with
 *
 *     tests/test_ime.c:754: assert failed: polls > 0
 *     ERROR SUMMARY: 0 errors from 0 contexts
 *
 * - a green memory check next to a red test, over a SCHEDULE rather than
 * over the module. The producer had finished all 200000 publishes before
 * the consumer's first look, so the harness's "the loop body ran at least
 * once" assert fired with no torn buffer anywhere in sight.
 *
 * The schedule is gone from the suite (the handshake above makes the
 * interleaving deterministic), but the PROPERTY it was reaching for was
 * never asserted in a way that could fail: that a payload published
 * before the consumer looked is still delivered WHOLE. This case asserts
 * exactly that, with no thread and no race - the producer publishes on
 * this thread and is finished before the consumer looks.
 *
 * It is the regression test for the defect the CI flake was reporting: if
 * the handover ever drops a payload that was published before the consumer
 * arrived, this case fails, and it fails the same way every time. */
static int test_handover_after_the_producer_finished(void) {
    UT_CASE("a payload published before the consumer looked is still whole");
    {
        in_ime_reset();
        char payload[TEAR_LEN + 1];
        memset(payload, 'A', TEAR_LEN);
        payload[TEAR_LEN] = '\0';
        in_on_ime_preedit(payload, 0, -1, AME_IME_BACKEND_WAYLAND);
        /* The producer is finished BEFORE the consumer looks. */

        char buf[256];
        int cur = 0, sel = 0;
        int updated = in_ime_composition(buf, sizeof buf, &cur, &sel);
        UT_ASSERT(updated);
        UT_ASSERT(strlen(buf) == TEAR_LEN);
        for (size_t i = 1; i < TEAR_LEN; i++)
            UT_ASSERT(buf[i] == buf[0]);
    }
    return 0;
}

/* --- committed text -------------------------------------------------------- */

static int test_committed_text(void) {
    UT_CASE("committed text is delivered in order");
    {
        in_ime_reset();
        in_on_ime_commit("hello");
        in_on_ime_commit(" world");
        char buf[64];
        UT_ASSERT(in_text_poll(buf, sizeof buf) == 5);
        UT_ASSERT(!strcmp(buf, "hello"));
        UT_ASSERT(in_text_poll(buf, sizeof buf) == 6);
        UT_ASSERT(!strcmp(buf, " world"));
        UT_ASSERT(in_text_poll(buf, sizeof buf) == 0);
    }

    UT_CASE("focus loss cancels the composition");
    {
        in_ime_reset();
        in_on_ime_preedit("composing", 0, -1, AME_IME_BACKEND_WAYLAND);
        in_on_ime_focus_lost();
        char buf[64]; int cur = 0, sel = 0;
        UT_ASSERT(in_ime_composition(buf, sizeof buf, &cur, &sel));
        UT_ASSERT(buf[0] == '\0');
        UT_ASSERT(cur == -1);
    }

    UT_CASE("focus loss drains the pending text via a watermark");
    {
        /* The producer must NOT write the consumer's tail: it publishes a
         * watermark and the consumer advances its own tail. The observable
         * effect is the same - the pending text is gone - but the ownership
         * is the consumer's, which is what makes it race-free. */
        in_ime_reset();
        in_on_ime_commit("pending");
        in_on_ime_focus_lost();
        char buf[64];
        UT_ASSERT(in_text_poll(buf, sizeof buf) == 0);
    }

    UT_CASE("text committed AFTER the focus loss survives");
    {
        /* The watermark is clamped to the head at the time of the clear, so
         * a commit that lands afterwards is not swallowed. */
        in_ime_reset();
        in_on_ime_commit("before");
        in_on_ime_focus_lost();
        in_on_ime_commit("after");
        char buf[64];
        int got = in_text_poll(buf, sizeof buf);
        UT_ASSERT(got == 5);
        UT_ASSERT(!strcmp(buf, "after"));
    }

    UT_CASE("the queue is bounded and the overflow is counted");
    {
        in_ime_reset();
        /* More commits than the queue has slots. */
        for (int i = 0; i < 64; i++)
            in_on_ime_commit("xxxx");
        UT_ASSERT(in_ime_text_dropped() > 0);
    }

    UT_CASE("text input can be enabled and disabled");
    {
        in_text_input_enable(true);
        UT_ASSERT(in_text_input_enabled());
        in_text_input_enable(false);
        UT_ASSERT(!in_text_input_enabled());
    }
    return 0;
}

int main(void) {
    printf("=== test_ime ===\n");
    if (test_producer_matrix()) return 1;
    if (test_sentinels())        return 1;
    if (test_malformed())        return 1;
    if (test_truncation())       return 1;
    if (test_atomic_protocol())  return 1;
#if defined(AME_IME_TEST)
    if (test_interleavings())    return 1;
#endif
    if (test_threaded_handover()) return 1;
    if (test_handover_after_the_producer_finished()) return 1;
    if (test_committed_text())   return 1;
    return ut_done("test_ime");
}
