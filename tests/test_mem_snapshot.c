/* tests — the memory game's published render snapshot must be FULLY
 * DETERMINED (issue #208 section 6).
 *
 * WHY THIS FILE EXISTS. The memory_game logic thread publishes a render
 * snapshot into a seqlock buffer that the render thread copies out
 * (AME_SNAP_DEFINE, include/ame/ame.h). The publisher built that snapshot
 * as a STACK local and filled only the first `count` entries of its eight
 * per-card arrays:
 *
 *     static void publish_snapshot(int hover) {
 *         mem_snap s;                             <-- NOT initialised
 *         ...
 *         for (int i = 0; i < SIM->count; i++)    <-- only [0, count)
 *             s.matched_at[i] = SIM->card[i].matched_at;
 *         ...
 *         mem_snap_publish(&SNAP, &s);
 *     }
 *
 * but mem_snap_publish() copies the WHOLE struct - sizeof(mem_snap),
 * every byte - into the shared buffer, and the render thread copies the
 * whole struct back out of it. So every publish shipped the tail of
 * every array as INDETERMINATE stack bytes.
 *
 * This is not an edge case. The default hot-seat board is 4x4 = 16 cards
 * against a MEM_MAX_CARDS = 64 array, so 48 of every array were
 * indeterminate in the DEFAULT configuration, on every frame. The online
 * mirror is the same shape (mem_net.c's decode_state() sets the mirror's
 * count to the server's card count).
 *
 * Nothing reads past `count` today - every render loop is
 * `for (i = 0; i < s->count; i++)` - so no wrong pixel reaches the
 * screen. That is exactly WHY it survived: the defect is invisible to
 * every current test, and the day a reader iterates the arrays to
 * MEM_MAX_CARDS the garbage becomes visible.
 *
 * It is still a real defect:
 *   - reading an indeterminate float is undefined behaviour (C11
 *     6.2.6.1p5 - a trap representation may be read);
 *   - ame_snap_store_relaxed() copies those bytes with word-atomic
 *     stores, so the indeterminate floats ARE read;
 *   - what is published is STACK RESIDUE - whatever the logic thread's
 *     stack happened to hold - into a buffer the render thread reads.
 *
 * THE TEST drives the REAL publisher: the app's own source is compiled
 * into this binary, unmodified, the way tests/test_obj_fault.c compiles
 * src/obj.c. A copy of the publisher in the test would prove nothing.
 */
#include "utest.h"

#include <stdio.h>
#include <stdint.h>
#include <string.h>

/* The REAL publisher, in place. */
#include "../examples/memory_game/mem_app.c"

/* --- the platform service ------------------------------------------------
 *
 * The memory_game app calls four platform-service entry points that the
 * BOOTSTRAP provides (src/app_sdl.c on desktop, src/app_web.c on the
 * web). The bootstrap also owns main(), so it cannot be linked into a
 * test binary. These stubs satisfy the link and are NEVER called: the
 * publisher under test is platform-free, and nothing here enters the
 * render or the event loop.
 */
void ame_request_quit(void) { }
void ame_cursor_visible(bool on) { (void)on; }
double ame_time_seconds(void) { return 0.0; }
void ame_sleep_seconds(double seconds) { (void)seconds; }

/* --- the stack poison -----------------------------------------------------
 *
 * The publisher's snapshot is a STACK local, so "uninitialised" means
 * "whatever was on the stack" - which in an ordinary run is often zero.
 * A test that passes by luck is not a test.
 *
 * So the stack region the publisher's frame will occupy is filled with a
 * known pattern first. The recipe works on any downward-growing stack
 * (x86-64 SysV, AArch64, MSVC): a helper with a large local array
 * poisons the memory it occupies, and the publisher's frame - allocated
 * at the same stack depth - then lands inside that poisoned region. The
 * buffer is volatile so the compiler cannot delete the stores as dead,
 * and it is 16 KB so the publisher's ~1.5 KB frame sits well inside it.
 *
 * The poison also makes the red baseline self-evident: the offending
 * bytes in the failure message ARE the poison pattern, which is proof
 * that the pattern reached the publisher's frame.
 */
#define POISON_BYTES 16384
#define POISON_BYTE  0xA5

/* Read back one byte, so the array is USED and not merely set (and so the
 * sink proves the pattern was actually written). */
static volatile unsigned char g_poison_sink;

/* NOT inlined: inlined, the buffer would move into the CALLER's frame -
 * above the publisher's frame - and the pattern would never reach it.
 * (Measured: at -O3 the inlined helper missed the publisher's frame
 * entirely, and the tail residue was a fragment of an unrelated string
 * instead of the pattern.) */
#if defined(__GNUC__) || defined(__clang__)
#define AME_NOINLINE __attribute__((noinline))
#elif defined(_MSC_VER)
#define AME_NOINLINE __declspec(noinline)
#else
#define AME_NOINLINE
#endif

AME_NOINLINE static void poison_stack(void) {
    volatile unsigned char buf[POISON_BYTES];
    for (size_t i = 0; i < POISON_BYTES; i++)
        buf[i] = POISON_BYTE;
    g_poison_sink = buf[0];
}

/* The publisher is called through a volatile pointer so the compiler
 * cannot inline it into this frame: inlined, its "frame" would be this
 * function's own locals - ABOVE the poisoned region - and the test would
 * measure the wrong thing. */
static void (*volatile publish_fn)(int) = publish_snapshot;

/* --- the check ------------------------------------------------------------ */

/* The raw bits of a float, so a failure names the PATTERN that was found:
 * a tail full of 0xa5a5a5a5 is the stack poison, and says so. */
static unsigned float_bits(float v) {
    union { float f; uint32_t u; } c;
    c.f = v;
    return c.u;
}

/* Every byte of the published snapshot must be DETERMINED. The fix makes
 * the whole struct zero-initialised, so the tail past `count` is zero;
 * the head carries the live values. */
static int tail_is_zero(const mem_snap *f, int count) {
    for (int i = count; i < MEM_MAX_CARDS; i++) {
        if (f->x[i] != 0.0f) { printf("    x[%d] = %g (bits 0x%08x, expected 0)\n", i, (double)f->x[i], float_bits(f->x[i])); return 0; }
        if (f->y[i] != 0.0f) { printf("    y[%d] = %g (bits 0x%08x, expected 0)\n", i, (double)f->y[i], float_bits(f->y[i])); return 0; }
        if (f->z[i] != 0.0f) { printf("    z[%d] = %g (bits 0x%08x, expected 0)\n", i, (double)f->z[i], float_bits(f->z[i])); return 0; }
        if (f->angle[i] != 0.0f) { printf("    angle[%d] = %g (bits 0x%08x, expected 0)\n", i, (double)f->angle[i], float_bits(f->angle[i])); return 0; }
        if (f->lift[i] != 0.0f) { printf("    lift[%d] = %g (bits 0x%08x, expected 0)\n", i, (double)f->lift[i], float_bits(f->lift[i])); return 0; }
        if (f->matched[i] != 0) { printf("    matched[%d] = %u (expected 0)\n", i, (unsigned)f->matched[i]); return 0; }
        if (f->pair[i] != 0) { printf("    pair[%d] = %u (expected 0)\n", i, (unsigned)f->pair[i]); return 0; }
        if (f->matched_at[i] != 0.0f) { printf("    matched_at[%d] = %g (bits 0x%08x, expected 0)\n", i, (double)f->matched_at[i], float_bits(f->matched_at[i])); return 0; }
    }
    return 1;
}

/* The live part must still be live: a snapshot that is all zeros would
 * pass the tail check and mean nothing. */
static int head_is_live(const mem_snap *f, const mem_game *g) {
    for (int i = 0; i < g->count; i++) {
        float p[3];
        board_pos(i, p);
        if (f->x[i] != p[0]) { printf("    x[%d] = %g, expected %g\n", i, (double)f->x[i], (double)p[0]); return 0; }
        if (f->y[i] != p[1]) { printf("    y[%d] = %g, expected %g\n", i, (double)f->y[i], (double)p[1]); return 0; }
        if (f->z[i] != p[2]) { printf("    z[%d] = %g, expected %g\n", i, (double)f->z[i], (double)p[2]); return 0; }
        if (f->angle[i] != g->card[i].angle) { printf("    angle[%d] = %g, expected %g\n", i, (double)f->angle[i], (double)g->card[i].angle); return 0; }
        if (f->matched[i] != g->card[i].matched) { printf("    matched[%d] = %u, expected %u\n", i, (unsigned)f->matched[i], (unsigned)g->card[i].matched); return 0; }
        if (f->pair[i] != g->card[i].pair) { printf("    pair[%d] = %u, expected %u\n", i, (unsigned)f->pair[i], (unsigned)g->card[i].pair); return 0; }
        if (f->matched_at[i] != g->card[i].matched_at) { printf("    matched_at[%d] = %g, expected %g\n", i, (double)f->matched_at[i], (double)g->card[i].matched_at); return 0; }
    }
    return 1;
}

/* A distinguishable board: two cards carry live values, so the head
 * check has something to look at. */
static void set_up_board(mem_game *g, int cols, int rows) {
    mem_reset(g, cols, rows, 12345u);
    g->score[0] = 3;
    g->score[1] = 1;
    g->turn = 1;
    g->phase = MEM_PHASE_PICK2;
    g->t = 12.5f;
    g->over_t = 0.0f;
    if (g->count > 0) {
        g->card[0].matched = 1;
        g->card[0].matched_at = 3.25f;
        g->card[0].angle = 45.0f;
    }
    if (g->count > 1) {
        g->card[1].matched_at = 7.5f;
        g->card[1].angle = 90.0f;
    }
}

int main(void) {
    mem_snap frame;
    mem_snap frame2;

    mem_snap_snap_init(&SNAP);

    /* --- case 1: the DEFAULT hot-seat board (4x4 = 16 cards of 64) ---- */
    UT_CASE("the default board publishes a determined snapshot");
    set_up_board(&G, GRID_COLS, GRID_ROWS);
    poison_stack();
    publish_fn(-1);
    UT_ASSERT(mem_snap_latest_copy(&SNAP, &frame));
    UT_ASSERTF(frame.count == G.count, "count is %d, expected %d",
                frame.count, G.count);
    UT_ASSERTF(frame.score[0] == 3 && frame.score[1] == 1,
                "score is %d:%d, expected 3:1", frame.score[0], frame.score[1]);
    UT_ASSERTF(frame.turn == 1, "turn is %d, expected 1", frame.turn);
    UT_ASSERTF(frame.phase == (int)MEM_PHASE_PICK2,
                "phase is %d, expected %d", frame.phase, (int)MEM_PHASE_PICK2);
    UT_ASSERTF(frame.hover == -1, "hover is %d, expected -1", frame.hover);
    UT_ASSERTF(frame.winner == -2, "winner is %d, expected -2", frame.winner);
    UT_ASSERTF(frame.sim_t == 12.5f, "sim_t is %g, expected 12.5",
                (double)frame.sim_t);
    UT_ASSERT(head_is_live(&frame, &G));
    UT_ASSERTF(tail_is_zero(&frame, G.count),
                "the tail past count (%d) is not determined", G.count);

    /* --- case 2: the published bytes must not depend on the stack ------
     * The same board, published from a differently poisoned stack, must
     * produce the SAME bytes. A snapshot that carries stack residue
     * cannot: this is the property the defect actually breaks, and it
     * holds whatever fill value the fix chooses. */
    UT_CASE("the published snapshot does not depend on the stack");
    poison_stack();
    publish_fn(-1);
    UT_ASSERT(mem_snap_latest_copy(&SNAP, &frame2));
    UT_ASSERTF(memcmp(&frame, &frame2, sizeof frame) == 0,
                "two publishes from different stacks differ");

    /* --- case 3: a smaller board (the online mirror's shape) ---------- */
    UT_CASE("a smaller board publishes a determined snapshot");
    set_up_board(&G, 2, 1);
    poison_stack();
    publish_fn(1);
    UT_ASSERT(mem_snap_latest_copy(&SNAP, &frame));
    UT_ASSERTF(frame.count == 2, "count is %d, expected 2", frame.count);
    UT_ASSERTF(frame.hover == 1, "hover is %d, expected 1", frame.hover);
    UT_ASSERT(head_is_live(&frame, &G));
    UT_ASSERTF(tail_is_zero(&frame, G.count),
                "the tail past count (%d) is not determined", G.count);

    /* --- case 4: a single card ---------------------------------------- */
    UT_CASE("a one-card board publishes a determined snapshot");
    set_up_board(&G, 1, 1);
    poison_stack();
    publish_fn(0);
    UT_ASSERT(mem_snap_latest_copy(&SNAP, &frame));
    UT_ASSERTF(frame.count == 1, "count is %d, expected 1", frame.count);
    UT_ASSERT(head_is_live(&frame, &G));
    UT_ASSERTF(tail_is_zero(&frame, G.count),
                "the tail past count (%d) is not determined", G.count);

    /* --- case 5: the wire encode publishes exactly the cards it writes
     * (the mem_net sibling of the snapshot defect: an unclamped count
     * drove the tag and the length while the card loop wrote at most
     * MEM_MAX_CARDS entries - a corrupt game claimed a payload longer
     * than what was written, sending indeterminate bytes and a length
     * past the caller's buffer). ------------------------------- */
    UT_CASE("encode_state publishes exactly the cards it writes");
    {
        mem_game g;
        memset(&g, 0, sizeof g);
        g.count = MEM_MAX_CARDS + 8;
        g.first = g.second = -1;
        for (int i = 0; i < MEM_MAX_CARDS; i++)
            g.card[i].pair = (uint8_t)(i % 4);
        uint8_t out[MEM_NET_MAX_PAYLOAD];
        memset(out, 0xAA, sizeof out);
        uint16_t len = 0xFFFF;
        mem_net_encode_state(&g, out, &len);
        UT_ASSERTF(len == 10 + MEM_MAX_CARDS * 7, "len is %u, expected %d",
                    (unsigned)len, 10 + MEM_MAX_CARDS * 7);
        UT_ASSERTF(out[2] == MEM_MAX_CARDS, "count tag is %u, expected %d",
                   (unsigned)out[2], MEM_MAX_CARDS);
        int clean = 1;
        for (int i = len; i < (int)sizeof out; i++)
            if (out[i] != 0xAA)
                clean = 0;
        UT_ASSERTF(clean, "bytes past the claimed length were written");
        /* a negative count must not wrap the u16 length */
        g.count = -3;
        mem_net_encode_state(&g, out, &len);
        UT_ASSERTF(len == 10 && out[2] == 0, "negative count: len=%u tag=%u",
                   (unsigned)len, (unsigned)out[2]);
    }

    UT_OK();
    return ut_done("test_mem_snapshot");
}
