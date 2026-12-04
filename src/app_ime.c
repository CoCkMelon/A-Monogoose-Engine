/* ame-next — IME / text-input translation (docs/ime.txt).
 *
 * WHY A SEPARATE MODULE. The platform layer receives OS IME events with the
 * cursor expressed in the PRODUCER'S units, and the six SDL 3.4.16 producers
 * do not agree on what those units are. This module is the single place that
 * converts them, so the translation exists once and is headless-testable
 * without SDL, a window or an IME.
 *
 * THE UNITS (verified against libsdl-org/SDL release-3.4.16, the revision this
 * repo pins in .github/workflows/ci.yml):
 *
 *   Wayland   src/video/wayland/SDL_waylandevents.c:3069-3094
 *   X11/XIM   src/video/x11/SDL_x11keyboard.c:557-582
 *   macOS     src/video/cocoa/SDL_cocoakeyboard.m:139-144
 *   IBus      src/core/linux/SDL_ibus.c:160-161, :256-260
 *   Fcitx     src/core/linux/SDL_fcitx.c:149-195
 *       -> the cursor is a CODEPOINT index. SDL converts the protocol's own
 *          units (Wayland byte cursors, Fcitx byte cursors) with
 *          SDL_utf8strnlen before the event is sent.
 *
 *   Windows   src/video/windows/SDL_windowskeyboard.c:811, :879-880, :930-934
 *       -> the cursor is a UTF-16 CODE UNIT index (GCS_CURSORPOS is in
 *          WCHARs). The delivered text is UTF-8. One codepoint is one UTF-16
 *          unit for the BMP and TWO for anything above U+FFFF, so a
 *          codepoint-indexed translation is WRONG on Windows for non-BMP
 *          text. This module counts UTF-16 units per codepoint
 *          (cp > 0xFFFF ? 2 : 1) on that path.
 *
 * THE CANONICAL UNIT IS A UTF-8 BYTE OFFSET. That is the same identifier the
 * text layer already uses for "where is this character in the input string":
 * ame_txt_el.src_byte is documented as the exact byte<->element bridge
 * (include/ame/text.h:74). Normalising the IME cursor to byte offsets reuses
 * that bridge instead of inventing a second one.
 *
 * MALFORMED INPUT IS REJECTED, NOT REPAIRED. SDL's own conversion is
 * TOLERANT, not validating: SDL_StepUTF8 (src/stdlib/SDL_string.c:207-256)
 * substitutes U+FFFD for a bad byte and advances one byte, so its character
 * count and a strict count disagree from the first malformed byte onwards -
 * and the disagreement is BEFORE the cursor, so the cursor index itself is
 * wrong. The engine's own src/text.c:328 utf8_next() is permissive in a
 * different way (it accepts overlong C0/C1 and E0 80 80, surrogates
 * ED A0 80 and > U+10FFFF, and on a truncated sequence consumes only the lead
 * byte) and it drives TEXT LAYOUT, so it is NOT touched here: strict
 * validation is a separate, clearly-scoped decoder below. The agreed policy
 * (issue #3, owner ruling) is REJECT: a malformed preedit is DROPPED and the
 * last valid preedit buffer is preserved. Sanitising would change the byte
 * boundaries SDL precomputed for the cursor, so it would have to re-derive
 * the cursor against text SDL never saw.
 *
 * THE TEXT IS COPIED HERE, DURING EVENT HANDLING. SDL_SendEditingText stores
 * the string with SDL_CreateTemporaryString -> SDL_FreeLater
 * (src/events/SDL_events.c:366); it is released at the top of the next
 * SDL_PumpEventsInternal (:1497-1503). The platform layer must therefore
 * pass the pointer in and get a COPY out before it returns - which is also
 * the natural point to enforce "the copy completes before the slot is
 * published", which the atomic protocol needs anyway.
 *
 * THREADING. One producer (the platform thread) writes; one consumer (the
 * logic thread) reads. The handover is a THREE-SLOT permutation exchange
 * driven by ONE atomic word, so the producer can never write into the slot
 * the consumer holds:
 *
 *   bits 0..1  ready     - the slot the producer published most recently
 *   bits 2..3  consumed  - the slot the consumer holds a lease on
 *   bit  2     has_new   - a publish newer than the consumer has taken
 *   bit  3     published - something has ever been published
 *
 * The THIRD role - the producer's write slot - is deliberately NOT in the
 * shared word. It lives in a plain producer-private variable.
 *
 * WHY. The first version of this module kept all three roles in the atomic
 * word and had the producer read its write target out of it. ThreadSanitizer
 * found that as a DATA RACE: the producer's load of the word can return a
 * STALE value, and a stale write target can be the slot the consumer is
 * reading - so the producer would memcpy over the buffer the consumer was
 * copying, tearing the preedit. Keeping the write slot private removes the
 * stale read entirely: the producer's target can never be stale, and the
 * consumer never learns it.
 *
 * {ready, consumed, write} is always a permutation of {0,1,2}: a publish
 * swaps ready<->write, an acquire swaps ready<->consumed. A swap cannot
 * break a permutation, so write != consumed ALWAYS, and the producer's write
 * target is never the leased slot. There is no window between "deciding to
 * read slot A" and "slot A being marked leased", which is the window a
 * seqlock or a two-slot handshake would leave open.
 *
 * The consumer KEEPS its lease between polls, so a repeated poll with no new
 * publish returns the SAME preedit and reports updated == false. Each
 * published slot also carries a monotonic uint64_t seq, so a caller can tell
 * "same preedit" from "same bytes, new composition" without comparing text.
 */

#include <ame/ame.h>
#include <ame/input.h>

#include <stdatomic.h>
#include <string.h>

/* --- limits ---------------------------------------------------------------- */

/* One preedit slot's worth of UTF-8. A preedit is a single composing run:
 * it is replaced wholesale, never queued, so a fixed bound is honest. */
#ifndef AME_IME_MAX_BYTES
#define AME_IME_MAX_BYTES 1024
#endif

/* Committed-text queue depth, in CHUNKS. Bounded on purpose: a
 * multi-megabyte paste must not become unbounded allocation (docs/ime.txt). */
#ifndef AME_TEXT_CHUNKS
#define AME_TEXT_CHUNKS 32
#endif

enum {
    IME_SLOTS      = 3,
    IME_ST_READY   = 0,   /* r: the slot the producer published most recently */
    IME_ST_CONSUMED = 4, /* c: the slot the consumer is reading */
    IME_ST_HAS_NEW = 2,
    IME_ST_PUBLISHED = 3,
};

#define IME_ROLE_MASK 3u

/* --- state ----------------------------------------------------------------- */

typedef struct {
    char     text[AME_IME_MAX_BYTES]; /* NUL-terminated */
    int      cursor;      /* UTF-8 byte offset, or -1 for "no cursor" */
    int      sel_len;     /* UTF-8 byte length, or -1 for "no selection" */
    uint64_t seq;         /* monotonic; stamped at publish time */
} ime_slot;

/* THE THREE SLOTS, AND WHO OWNS EACH.
 *
 *   r  (ready)    - the slot the producer published most recently. SHARED:
 *                   the producer sets it on publish, the consumer takes it on
 *                   acquire. It is the handover slot.
 *   c  (consumed) - the slot the consumer is reading. CONSUMER-OWNED: only
 *                   the consumer changes it, and the producer preserves it.
 *   w  (write)    - the slot the producer writes into. PRODUCER-OWNED: only
 *                   the producer changes it, and it lives in a PLAIN variable
 *                   here, NOT in the shared word.
 *
 * WHY w IS NOT IN THE SHARED WORD. The first version of this module kept all
 * three roles in the atomic word and had the producer read its write target
 * out of it. That is a DATA RACE, and ThreadSanitizer found it: the
 * producer's load of the word may return a STALE value, and a stale write
 * target can be the slot the consumer is reading. The producer would then
 * memcpy over the buffer the consumer is copying - a torn preedit.
 *
 * The fix is the classic triple-buffer ownership rule: the producer's write
 * slot is PRIVATE to the producer, so it can never be stale, and the consumer
 * never learns it. Both sides only ever touch the shared `r`.
 *
 * The invariant {r, c, w} is always a permutation of {0,1,2}: a publish
 * swaps r with w, an acquire swaps r with c. A swap cannot break a
 * permutation, so w != c ALWAYS - and the producer writes into w while the
 * consumer reads c. They never collide.
 *
 * The INITIAL state must already be a valid permutation, or the very first
 * publish would write a slot the consumer holds: r = 1, c = 2, w = 0. */
#define IME_STATE_INITIAL \
    ((uint32_t)(1u << IME_ST_READY) | (uint32_t)(2u << IME_ST_CONSUMED))

static struct {
    ime_slot       slot[IME_SLOTS];
    _Atomic uint32_t state;
    _Atomic uint64_t seq;
} G = {
    .state = IME_STATE_INITIAL,
};

/* The producer's private write slot. Only the producer thread writes it, so
 * it never needs an atomic load and can never be stale. */
static unsigned g_write_slot = 0;

/* Committed text: a ring of CHUNKS. A chunk is one committed run; the
 * consumer may take it in pieces, so each chunk carries how much has already
 * been handed out. */
typedef struct {
    char     text[AME_IME_MAX_BYTES];
    uint32_t len;         /* bytes in the chunk */
    uint32_t off;         /* bytes already handed to the consumer */
} ime_chunk;

static struct {
    ime_chunk       slot[AME_TEXT_CHUNKS];
    _Atomic uint32_t head;
    _Atomic uint32_t tail;
    _Atomic uint32_t dropped;      /* bytes lost to a full queue */
    _Atomic uint32_t rejected;     /* events dropped as malformed */
    /* The clear watermark, in the repo's own idiom (src/input.c:200-230).
     * The CONSUMER owns `tail`; a producer-side clear must NOT write it,
     * or the producer and the consumer race on the same word. Instead the
     * producer publishes the head value it wants the queue drained TO, and
     * the consumer advances its own tail on its next poll. */
    _Atomic uint32_t clear_to;     /* drain target published by a clear */
    _Atomic uint32_t clear_gen;    /* bumped on every clear */
} T;

static _Atomic bool g_text_input_enabled;

/* The consumer's private view of the clear generation. Only the consumer
 * thread touches it, so it needs no atomicity. */
static uint32_t g_clear_gen = 0;

/* --- deterministic interleaving hooks (tests only) ------------------------- */

/* The owner asked for "targeted unit tests exercising thread interleavings at
 * every step of the atomic state transition", not just a soak: a soak proves
 * the absence of an observed failure, not the presence of the guarantee.
 *
 * These hooks let a test STOP a thread at a named point and resume it, so
 * each interleaving is reproduced exactly rather than hoped for. They are
 * compiled out unless AME_IME_TEST is defined, so they cost the shipping
 * build nothing.
 *
 * Each hook takes the thread's own id, so a test can tell the producer from
 * the consumer. A hook returning non-zero ABORTS the operation - that is how
 * the tests simulate "the consumer was preempted right here". */
#if defined(AME_IME_TEST)
typedef enum {
    AME_IME_HOOK_PUBLISH_AFTER_WRITE = 0, /* payload written, CAS not yet done */
    AME_IME_HOOK_PUBLISH_AFTER_CAS,       /* publish visible to the consumer */
    AME_IME_HOOK_ACQUIRE_BEFORE_CAS,      /* consumer decided, not yet claimed */
    AME_IME_HOOK_ACQUIRE_AFTER_CAS,       /* consumer holds the slot */
    AME_IME_HOOK_ACQUIRE_BEFORE_COPY,     /* consumer about to copy the slot */
    AME_IME_HOOK_POLL_AFTER_LOAD,         /* consumer loaded tail+head */
    AME_IME_HOOK_COUNT
} ame_ime_hook_point;

typedef int (*ame_ime_hook_fn)(ame_ime_hook_point pt, int thread_id, void *ud);

static ame_ime_hook_fn g_hook = NULL;
static void *g_hook_ud = NULL;

void ame_ime_set_hook(ame_ime_hook_fn fn, void *ud) {
    g_hook = fn;
    g_hook_ud = ud;
}

static int ime_hook(ame_ime_hook_point pt, int tid) {
    if (!g_hook)
        return 0;
    return g_hook(pt, tid, g_hook_ud);
}
#else
#define ime_hook(pt, tid) 0
#endif

/* --- strict UTF-8 (the validation half) ------------------------------------ */

/* Decodes one codepoint at s[0..n). Returns the number of bytes consumed and
 * stores the codepoint, or 0 if the sequence is not valid RFC 3629 UTF-8.
 *
 * STRICT means: no overlong forms, no UTF-16 surrogate halves (U+D800..DFFF),
 * nothing above U+10FFFF, and no truncated tail sequence. This is a
 * DELIBERATELY different decoder from src/text.c's utf8_next, which is
 * permissive and drives text layout. */
static int ime_decode_strict(const char *s, size_t n, uint32_t *cp_out) {
    const unsigned char *p = (const unsigned char *)s;
    if (n == 0)
        return 0;
    if (p[0] < 0x80u) {
        *cp_out = p[0];
        return 1;
    }
    if (p[0] >= 0xC2u && p[0] <= 0xDFu) {
        if (n < 2 || (p[1] & 0xC0u) != 0x80u)
            return 0;
        *cp_out = ((uint32_t)(p[0] & 0x1Fu) << 6) | (uint32_t)(p[1] & 0x3Fu);
        return 2;
    }
    if (p[0] >= 0xE0u && p[0] <= 0xEFu) {
        if (n < 3 || (p[2] & 0xC0u) != 0x80u)
            return 0;
        if (p[0] == 0xE0u) {
            if (p[1] < 0xA0u || p[1] > 0xBFu)   /* overlong */
                return 0;
        } else if (p[0] == 0xEDu) {
            if (p[1] < 0x80u || p[1] > 0x9Fu)   /* surrogate half */
                return 0;
        } else {
            if ((p[1] & 0xC0u) != 0x80u)
                return 0;
        }
        *cp_out = ((uint32_t)(p[0] & 0x0Fu) << 12) |
                  ((uint32_t)(p[1] & 0x3Fu) << 6) |
                  (uint32_t)(p[2] & 0x3Fu);
        return 3;
    }
    if (p[0] >= 0xF0u && p[0] <= 0xF4u) {
        if (n < 4 || (p[2] & 0xC0u) != 0x80u || (p[3] & 0xC0u) != 0x80u)
            return 0;
        if (p[0] == 0xF0u) {
            if (p[1] < 0x90u || p[1] > 0xBFu)   /* overlong */
                return 0;
        } else if (p[0] == 0xF4u) {
            if (p[1] < 0x80u || p[1] > 0x8Fu)   /* above U+10FFFF */
                return 0;
        } else {
            if ((p[1] & 0xC0u) != 0x80u)
                return 0;
        }
        *cp_out = ((uint32_t)(p[0] & 0x07u) << 18) |
                  ((uint32_t)(p[1] & 0x3Fu) << 12) |
                  ((uint32_t)(p[2] & 0x3Fu) << 6) |
                  (uint32_t)(p[3] & 0x3Fu);
        return 4;
    }
    return 0;   /* continuation byte in lead position, C0/C1, or F5..FF */
}

/* True when the whole string is valid strict UTF-8. */
static bool ime_utf8_valid(const char *s, size_t n) {
    size_t i = 0;
    while (i < n) {
        uint32_t cp;
        int w = ime_decode_strict(s + i, n - i, &cp);
        if (w <= 0)
            return false;
        i += (size_t)w;
    }
    return true;
}

/* The length of the longest valid strict UTF-8 prefix that fits in `cap`
 * bytes. A truncated tail is dropped, so an incomplete lead byte is never
 * left at the end of a buffer. */
static size_t ime_truncate_utf8(const char *s, size_t n, size_t cap) {
    size_t i = 0, last_ok = 0;
    while (i < n) {
        uint32_t cp;
        int w = ime_decode_strict(s + i, n - i, &cp);
        if (w <= 0)
            break;
        if (i + (size_t)w > cap)
            break;
        i += (size_t)w;
        last_ok = i;
    }
    return last_ok;
}

/* --- unit -> byte offset --------------------------------------------------- */

/* The unit convention of a producer: a codepoint index for the five
 * producers that count characters, a UTF-16 code-unit index for Windows.
 * The five character-counting producers share one convention, so the
 * conversion is one function - but each producer is still NAMED, so the
 * platform layer says which one it is talking to and the table above it
 * can be checked against the SDL source. */
static bool ime_backend_is_utf16(ame_ime_backend be) {
    return be == AME_IME_BACKEND_WINDOWS;
}

/* Byte offset of the given UNIT index, or -1 when the index is past the end
 * of the text. Units are codepoints for the character-counting producers and
 * UTF-16 code units for Windows. The text MUST already be valid strict
 * UTF-8 (the caller validates first).
 *
 * A UTF-16 index that lands INSIDE a surrogate pair cannot name a character.
 * It is snapped to the START of the character that contains it, which is the
 * only honest answer: the alternative - reporting the end of that character
 * - would move the caret across a glyph. */
static int ime_unit_to_byte(const char *s, size_t n, ame_ime_backend be, int units) {
    if (units < 0)
        return -1;
    size_t i = 0;
    int u = 0;
    while (i < n) {
        if (u == units)
            return (int)i;               /* exactly on a boundary */
        uint32_t cp;
        int w = ime_decode_strict(s + i, n - i, &cp);
        if (w <= 0)
            break;                       /* cannot happen: validated */
        int step = (ime_backend_is_utf16(be) && cp > 0xFFFFu) ? 2 : 1;
        if (u + step > units)
            return (int)i;               /* inside this character: snap to it */
        u += step;
        i += (size_t)w;
    }
    if (u == units)
        return (int)i;                   /* index == total units */
    return -1;                          /* index past the end */
}

/* --- publishing ------------------------------------------------------------ */

/* Publish a preedit payload.
 *
 * The payload is written into the producer's slot BEFORE the publish CAS, and
 * the CAS is the release edge; the consumer's acquire CAS is the matching
 * acquire. The roles rotate among clean/dirty/reading, so the slot we write
 * is never the slot the consumer holds. */
static void ime_publish(const char *text, size_t n, int cursor, int sel_len) {
    uint32_t old = atomic_load_explicit(&G.state, memory_order_acquire);
    for (;;) {
        unsigned ready = (old >> IME_ST_READY) & IME_ROLE_MASK;

        /* The write target is the producer's PRIVATE slot: never stale, and
         * by the permutation invariant never the slot the consumer reads. */
        ime_slot *sl = &G.slot[g_write_slot];
        size_t w = ime_truncate_utf8(text, n, sizeof sl->text - 1);
        if (w > 0)
            memcpy(sl->text, text, w);
        sl->text[w] = '\0';
        sl->cursor  = cursor;
        sl->sel_len = sel_len;
        sl->seq = atomic_fetch_add_explicit(&G.seq, 1u, memory_order_relaxed) + 1u;

        /* Publish: swap the shared ready slot with our private write slot.
         * The payload was written ABOVE, so this CAS is the release edge the
         * consumer's acquire pairs with. */
        if (ime_hook(AME_IME_HOOK_PUBLISH_AFTER_WRITE, 0))
            return;
        uint32_t next = old;
        next = (next & ~(IME_ROLE_MASK << IME_ST_READY)) |
               ((g_write_slot & IME_ROLE_MASK) << IME_ST_READY);
        next |= (1u << IME_ST_HAS_NEW) | (1u << IME_ST_PUBLISHED);
        if (atomic_compare_exchange_weak_explicit(&G.state, &old, next,
                                                  memory_order_release,
                                                  memory_order_relaxed)) {
            g_write_slot = ready;   /* the old ready slot is ours now */
            (void)ime_hook(AME_IME_HOOK_PUBLISH_AFTER_CAS, 0);
            return;
        }
        /* The CAS failed: the consumer moved the shared slot. Our private
         * write slot is unchanged and still ours, so the loop simply
         * re-copies the payload and retries. */
    }
}

/* --- public API: the platform layer ---------------------------------------- */

/* A preedit update. `text` is the SDL pointer and is only valid during the
 * event callback, so it is COPIED here, before this function returns.
 *
 * `start` and `length` are in the PRODUCER's units (see the table above).
 * `start < 0` means "no cursor"; `length < 0` means "cursor, no selection".
 * Both are passed through as -1 and never run through offset maths.
 *
 * A malformed preedit is REJECTED: the update is dropped, the last valid
 * preedit buffer is preserved, and the rejection is counted. */
void in_on_ime_preedit(const char *text, int start, int length,
                       ame_ime_backend backend) {
    if (!text)
        return;
    size_t n = strlen(text);
    if (!ime_utf8_valid(text, n)) {
        atomic_fetch_add_explicit(&T.rejected, 1u, memory_order_relaxed);
        return;                          /* REJECT: keep the last good preedit */
    }

    /* Convert the producer's units to UTF-8 byte offsets against the FULL
     * text first, then truncate; otherwise a cursor near the end would be
     * measured against a string that no longer exists. */
    int byte_start = -1;
    int byte_len = -1;
    if (start >= 0) {
        int bs = ime_unit_to_byte(text, n, backend, start);
        byte_start = (bs >= 0) ? bs : (int)n;
        if (length >= 0) {
            int bend = ime_unit_to_byte(text, n, backend, start + length);
            byte_len = (bend >= 0) ? (bend - byte_start) : 0;
            if (byte_len < 0)
                byte_len = 0;
        }
    }

    /* Truncate to the slot capacity at a codepoint boundary, then clamp the
     * cursor into the truncated text. The -1 SENTINELS ARE NOT CLAMPED: a
     * -1 cursor means "no cursor" and a -1 selection length means "cursor,
     * no selection", and running either through the clamp would turn a
     * meaningful "unset" into a real offset. */
    size_t w = ime_truncate_utf8(text, n, AME_IME_MAX_BYTES - 1);
    if (byte_start >= 0) {
        if (byte_start > (int)w)
            byte_start = (int)w;
        if (byte_len >= 0) {
            if (byte_len > (int)w - byte_start)
                byte_len = (int)w - byte_start;
            if (byte_len < 0)
                byte_len = 0;
        }
    }

    ime_publish(text, w, byte_start, byte_len);
}

/* Committed text: the IME finished and produced final text. It goes into the
 * chunk ring the logic thread drains. */
void in_on_ime_commit(const char *text) {
    if (!text)
        return;
    size_t n = strlen(text);
    if (!ime_utf8_valid(text, n)) {
        atomic_fetch_add_explicit(&T.rejected, 1u, memory_order_relaxed);
        return;
    }
    uint32_t head = atomic_load_explicit(&T.head, memory_order_relaxed);
    uint32_t tail = atomic_load_explicit(&T.tail, memory_order_acquire);
    if (head - tail >= (uint32_t)AME_TEXT_CHUNKS) {
        atomic_fetch_add_explicit(&T.dropped, (uint32_t)n, memory_order_relaxed);
        return;
    }
    ime_chunk *ch = &T.slot[head % (uint32_t)AME_TEXT_CHUNKS];
    size_t w = ime_truncate_utf8(text, n, sizeof ch->text - 1);
    if (w == 0)
        return;
    memcpy(ch->text, text, w);
    ch->text[w] = '\0';
    ch->len = (uint32_t)w;
    ch->off = 0;
    atomic_store_explicit(&T.head, head + 1u, memory_order_release);
    if (w < n)
        atomic_fetch_add_explicit(&T.dropped, (uint32_t)(n - w), memory_order_relaxed);
}

/* Focus loss: the composition is cancelled and the pending text queues are
 * cleared. The consumer sees an empty preedit. */
void in_on_ime_focus_lost(void) {
    /* Drain the committed-text queue WITHOUT writing the consumer's tail.
     * The producer publishes the watermark and bumps the generation; the
     * consumer advances its own tail on the next poll. Writing `tail` from
     * here would race the consumer's own advance - the exact hazard the
     * repository already documents for in_clear_down (src/input.c:203). */
    atomic_store_explicit(&T.clear_to,
                          atomic_load_explicit(&T.head, memory_order_acquire),
                          memory_order_release);
    atomic_fetch_add_explicit(&T.clear_gen, 1u, memory_order_release);
    /* The composition is cancelled: an empty preedit with no cursor. */
    ime_publish("", 0, -1, -1);
}

/* The logic thread asks for text input; the platform thread polls it. */
void in_text_input_enable(bool enable) {
    atomic_store_explicit(&g_text_input_enabled, enable, memory_order_release);
}

bool in_text_input_enabled(void) {
    return atomic_load_explicit(&g_text_input_enabled, memory_order_acquire);
}

/* --- public API: the logic thread ------------------------------------------ */

/* Drain committed text. Copies whole codepoints into `out` (NUL-terminated,
 * one byte reserved) and returns how many bytes were written, not counting
 * the NUL. 0 means there was nothing to read.
 *
 * A NEGATIVE return means the buffer was too small for the next codepoint:
 * the magnitude is the CAPACITY the caller needs, the NUL included. The
 * text is NOT consumed, so a poll with a buffer that big makes progress.
 * Reporting 0 there would be indistinguishable from "nothing pending",
 * and the text would sit in the queue forever - a caller polling a 3-byte
 * buffer for a 3-byte codepoint could never drain it. */
int in_text_poll(char *out, size_t cap) {
    if (!out || cap == 0)
        return 0;
    out[0] = '\0';
    uint32_t tail = atomic_load_explicit(&T.tail, memory_order_relaxed);
    uint32_t head = atomic_load_explicit(&T.head, memory_order_acquire);
    (void)ime_hook(AME_IME_HOOK_POLL_AFTER_LOAD, 1);

    /* Apply a pending clear watermark. The consumer owns `tail`, so only
     * the consumer may move it - the producer publishes where to drain TO.
     * The watermark is clamped to the current head: a clear issued before
     * the last commit must not discard text committed after it. */
    uint32_t gen = atomic_load_explicit(&T.clear_gen, memory_order_acquire);
    if (gen != g_clear_gen) {
        g_clear_gen = gen;
        uint32_t clear_to = atomic_load_explicit(&T.clear_to, memory_order_acquire);
        if (clear_to != tail && (uint32_t)(clear_to - tail) <= (uint32_t)(head - tail)) {
            tail = clear_to;
            atomic_store_explicit(&T.tail, tail, memory_order_release);
        }
    }

    if (tail == head)
        return 0;
    ime_chunk *ch = &T.slot[tail % (uint32_t)AME_TEXT_CHUNKS];
    if (ch->off >= ch->len) {
        atomic_store_explicit(&T.tail, tail + 1u, memory_order_release);
        return 0;
    }
    size_t room = (cap > 1) ? cap - 1 : 0;
    size_t left = (size_t)(ch->len - ch->off);
    size_t take = ime_truncate_utf8(ch->text + ch->off, left, room);
    if (take == 0) {
        /* The buffer cannot hold even the NEXT codepoint. Report the
         * capacity it needs and hand the chunk back, so the text is not
         * lost and a caller with a bigger buffer can make progress. */
        uint32_t cp;
        int need = ime_decode_strict(ch->text + ch->off, left, &cp);
        if (need <= 0)
            return 0;                   /* cannot happen: the chunk is valid */
        return -(need + 1);             /* the NUL is part of the capacity */
    }
    memcpy(out, ch->text + ch->off, take);
    out[take] = '\0';
    ch->off += (uint32_t)take;
    if (ch->off >= ch->len)
        atomic_store_explicit(&T.tail, tail + 1u, memory_order_release);
    return (int)take;
}

/* The current preedit. `cursor` and `sel_len` receive UTF-8 BYTE offsets
 * into `out` (-1 for "no cursor" / "no selection").
 *
 * Returns true when the preedit CHANGED since the previous call. The lease is
 * kept between calls, so a poll with no new publish returns the same preedit
 * and false. */
bool in_ime_composition(char *out, size_t cap, int *cursor, int *sel_len) {
    if (!out || cap == 0)
        return false;
    out[0] = '\0';
    if (cursor)
        *cursor = -1;
    if (sel_len)
        *sel_len = -1;

    uint32_t old = atomic_load_explicit(&G.state, memory_order_acquire);
    bool updated = false;
    unsigned consumed = (old >> IME_ST_CONSUMED) & IME_ROLE_MASK;
    (void)ime_hook(AME_IME_HOOK_ACQUIRE_BEFORE_CAS, 1);
    for (;;) {
        if (!(old & (1u << IME_ST_HAS_NEW)))
            break;                      /* nothing newer than what we hold */
        unsigned ready = (old >> IME_ST_READY) & IME_ROLE_MASK;
        /* Acquire: swap the shared ready slot with the slot we read. The
         * acquire half of this CAS is what pairs with the producer's
         * release, so the payload is visible whole. */
        uint32_t next = old;
        next = (next & ~(IME_ROLE_MASK << IME_ST_READY)) |
               ((consumed & IME_ROLE_MASK) << IME_ST_READY);
        next = (next & ~(IME_ROLE_MASK << IME_ST_CONSUMED)) |
               ((ready & IME_ROLE_MASK) << IME_ST_CONSUMED);
        next &= ~(1u << IME_ST_HAS_NEW);
        if (atomic_compare_exchange_weak_explicit(&G.state, &old, next,
                                                  memory_order_acq_rel,
                                                  memory_order_acquire)) {
            consumed = ready;
            updated = true;
            break;
        }
        /* The CAS failed: the producer published in between. Refresh and
         * retry - `consumed` is unchanged, we still hold our slot. */
    }

    if (!(old & (1u << IME_ST_PUBLISHED)))
        return false;                   /* nothing has ever been published */
    (void)ime_hook(AME_IME_HOOK_ACQUIRE_AFTER_CAS, 1);
    (void)ime_hook(AME_IME_HOOK_ACQUIRE_BEFORE_COPY, 1);
    /* Read the slot we hold. The producer writes into its PRIVATE slot,
     * which by the permutation invariant is never this one, so the copy
     * needs no lock and can never be torn. */
    const ime_slot *sl = &G.slot[consumed];
    size_t n = strlen(sl->text);

    /* Truncate at a CODPOINT boundary, not at a raw byte count: a byte
     * count would leave a half-emitted UTF-8 sequence at the end of the
     * buffer, and the caller's decoder would then see a malformed string
     * that the module itself would have rejected on the way in. The NUL is
     * reserved, so at most cap-1 bytes are copied. */
    if (n > cap - 1)
        n = ime_truncate_utf8(sl->text, n, cap - 1);
    memcpy(out, sl->text, n);
    out[n] = '\0';

    /* The offsets must describe the text that was actually emitted. A
     * cursor past the truncation point would index outside the buffer, so
     * it is clamped to the end - and the SENTINELS stay sentinels: -1
     * means "no cursor", and clamping it to 0 would turn an absent caret
     * into a caret at the start of the text. */
    if (cursor) {
        if (sl->cursor >= 0) {
            *cursor = (sl->cursor > (int)n) ? (int)n : sl->cursor;
        } else {
            *cursor = -1;
        }
    }
    if (sel_len) {
        if (sl->sel_len >= 0) {
            int room = (int)n - ((cursor && *cursor >= 0) ? *cursor : 0);
            *sel_len = (sl->sel_len > room) ? room : sl->sel_len;
        } else {
            *sel_len = -1;
        }
    }
    return updated;
}

/* The monotonic publication counter. A caller that polls the preedit can
 * compare it to detect "same bytes, new composition" without comparing the
 * text itself. */
uint64_t in_ime_seq(void) {
    return atomic_load_explicit(&G.seq, memory_order_acquire);
}

/* Diagnostics: how many events were dropped as malformed UTF-8, and how many
 * committed-text bytes were lost to a full queue. */
unsigned in_ime_rejected(void)    { return atomic_load_explicit(&T.rejected, memory_order_relaxed); }
unsigned in_ime_text_dropped(void) { return atomic_load_explicit(&T.dropped, memory_order_relaxed); }

#if defined(AME_IME_TEST)
/* Test-only: the three role indices, so the suite can assert the
 * PERMUTATION invariant directly instead of inferring it from behaviour.
 * {clean, dirty, reading} must always be a permutation of {0,1,2}: that is
 * what makes it impossible for the producer to write the slot the consumer
 * holds. */
void ame_ime_test_roles(unsigned *ready, unsigned *consumed, unsigned *write) {
    uint32_t st = atomic_load_explicit(&G.state, memory_order_acquire);
    if (ready)
        *ready = (st >> IME_ST_READY) & IME_ROLE_MASK;
    if (consumed)
        *consumed = (st >> IME_ST_CONSUMED) & IME_ROLE_MASK;
    if (write)
        *write = g_write_slot;
}
#endif

/* Reset everything: no preedit, no pending text, and the roles back to the
 * canonical permutation. */
void in_ime_reset(void) {
    atomic_store_explicit(&T.tail, atomic_load_explicit(&T.head, memory_order_relaxed),
                          memory_order_release);
    atomic_store_explicit(&T.rejected, 0u, memory_order_relaxed);
    atomic_store_explicit(&T.dropped, 0u, memory_order_relaxed);
    atomic_store_explicit(&T.clear_to, 0u, memory_order_relaxed);
    atomic_store_explicit(&T.clear_gen, 0u, memory_order_relaxed);
    g_clear_gen = 0;
    atomic_store_explicit(&G.state, IME_STATE_INITIAL, memory_order_release);
    atomic_store_explicit(&G.seq, 0u, memory_order_relaxed);
    /* The producer's private slot is reset with it, so {r, c, w} is a valid
     * permutation again. This is a LIFECYCLE call: it must not race a
     * producer, exactly like in_reset(). */
    g_write_slot = 0;
}
