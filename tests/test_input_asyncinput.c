/* tests — asyncinput backend: the relative-motion accumulator.
 *
 * The asyncinput backend is the native raw-input path: it reads evdev
 * REL_X/REL_Y events and turns them into a window-space mouse position,
 * because the SDL input path is compiled out on those builds (app_sdl.c).
 * Relative events carry no absolute position, so that position is
 * VIRTUAL: it accumulates the motion seen since the process started.
 *
 * The accumulator is bounded, because an unbounded one grows for the life
 * of the process and eventually leaves the range the engine's fixed-point
 * mouse coordinate can represent.
 *
 * The backend compiles src/input_asyncinput.c DIRECTLY rather than
 * linking the component, so the test can drive the accumulator through
 * its named hook points - those are compiled in only under
 * AME_ASYNCINPUT_TEST, a define the shipping component must not carry.
 * Same pattern as tests/test_ime.c.
 */
#include "utest.h"
#include <ame/ame.h>
#include <ame/input.h>

#include <asyncinput.h>

#include <string.h>

/* the test-only hooks, compiled into the backend under AME_ASYNCINPUT_TEST */
void ame_asyncinput_test_rel(int code, int value, float *x, float *y);
void ame_asyncinput_test_reset(void);

/* the bound the accumulator clamps to (see src/input_asyncinput.c) */
#define MOUSE_LIMIT 65536.0f

int main(void) {
    printf("=== test_input_asyncinput ===\n");
    in_reset();

    UT_CASE("relative motion accumulates into the virtual mouse position");
    ame_asyncinput_test_reset();
    in_reset();
    float vx = 0.0f, vy = 0.0f;
    ame_asyncinput_test_rel(NI_REL_X, 10, &vx, &vy);
    UT_ASSERT_NEAR(vx, 10.0f, 0.001f);
    UT_ASSERT_NEAR(vy, 0.0f, 0.001f);
    ame_asyncinput_test_rel(NI_REL_Y, -5, &vx, &vy);
    UT_ASSERT_NEAR(vx, 10.0f, 0.001f);
    UT_ASSERT_NEAR(vy, -5.0f, 0.001f);
    /* the engine sees the same position: the backend publishes it */
    float px = 0.0f, py = 0.0f;
    in_mouse_pos(&px, &py);
    UT_ASSERT_NEAR(px, 10.0f, 0.01f);
    UT_ASSERT_NEAR(py, -5.0f, 0.01f);

    UT_CASE("the accumulator is bounded, and recovers as motion reverses");
    ame_asyncinput_test_reset();
    in_reset();
    /* a long session of relative motion: without a bound this keeps
     * growing for the life of the process */
    for (int i = 0; i < 200; i++)
        ame_asyncinput_test_rel(NI_REL_X, 100000, &vx, &vy);
    UT_ASSERT_NEAR(vx, MOUSE_LIMIT, 0.001f);
    /* and it stops at the edge instead of leaving the fixed-point range */
    in_mouse_pos(&px, &py);
    UT_ASSERT_NEAR(px, MOUSE_LIMIT, 0.01f);
    UT_ASSERT(px < 1.0e7f);          /* nowhere near the int32 x16 limit */

    UT_CASE("the bound holds in the negative direction too");
    ame_asyncinput_test_reset();
    in_reset();
    for (int i = 0; i < 200; i++)
        ame_asyncinput_test_rel(NI_REL_Y, -100000, &vx, &vy);
    UT_ASSERT_NEAR(vy, -MOUSE_LIMIT, 0.001f);
    in_mouse_pos(&px, &py);
    UT_ASSERT_NEAR(py, -MOUSE_LIMIT, 0.01f);

    UT_CASE("motion back toward the origin is not swallowed by the bound");
    ame_asyncinput_test_reset();
    in_reset();
    ame_asyncinput_test_rel(NI_REL_X, 100000, &vx, &vy);
    UT_ASSERT_NEAR(vx, MOUSE_LIMIT, 0.001f);
    ame_asyncinput_test_rel(NI_REL_X, -1000, &vx, &vy);
    UT_ASSERT_NEAR(vx, MOUSE_LIMIT - 1000.0f, 0.001f);

    in_set_backend(NULL);
    return ut_done("test_input_asyncinput");
}
