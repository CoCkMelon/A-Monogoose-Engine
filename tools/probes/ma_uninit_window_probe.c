/* ma_uninit_window_probe.c -- is the #247 vendor guard load-bearing, or decoration?
 *
 * WHY THIS EXISTS. external/miniaudio/miniaudio.h carries exactly one local
 * patch (AME-VENDOR.txt, "VENDOR PATCHES"): in the epilogue of ma_audio_thread,
 *
 *     ma_device_op_do_uninit(pDevice, pOp != NULL ? pOp->pCompletionEvent : NULL);
 *
 * The condition it defends is a check-then-act window in ma_device_uninit():
 * the device status is set to ma_device_status_uninitialized BEFORE the
 * MA_DEVICE_OP_UNINIT operation is pushed, and the audio thread reads that
 * status without holding startStopLock. A reader that arrives inside that
 * window sees "uninitialized", takes the NON_BLOCKING path over an empty
 * queue, gets MA_NO_DATA_AVAILABLE with *ppOp == NULL, breaks out of its loop,
 * and dereferences pOp in the epilogue - a read at offsetof(ma_device_op,
 * pCompletionEvent) == 32 from a NULL base.
 *
 * The defect was observed as an intermittent segfault in the quiescence stress
 * on the Windows null backend (issue #247), around 1 in 20 CI runs. A RATE is
 * a poor way to defend a guard: at that rate ten clean runs are worth a
 * likelihood ratio under 2, and sixty runs would cost more CI than the bug.
 *
 * So this probe does not measure the rate. It holds the window open and asks
 * the only question that matters: with the window widened, does the unguarded
 * line fault, and does the guarded line not? If yes, the guard is
 * load-bearing. If the unguarded build does NOT fault, the instrument failed
 * to fire and this probe says so loudly instead of reporting a reassuring
 * green - see "the instrument must be armed", below.
 *
 * WHAT IS MEASURED. Three builds of the same 25-line harness, each against a
 * different copy of the vendor header, all with the null device backend so no
 * audio hardware is needed:
 *
 *   1. unguarded, window widened   must FAULT (SEGV at address 32)
 *   2. guarded,   window widened   must SURVIVE every round
 *   3. unguarded, stock            the local baseline: how often the natural
 *                                  window is hit, on this machine, with nothing
 *                                  widened
 *
 * THE WIDENING IS NOT PART OF THE SHIPPED HEADER. tools/probes/
 * ma_uninit_window_probe.sh copies miniaudio.h into a temp directory, derives
 * the unguarded copy (the upstream line, no guard), inserts the two widening
 * hunks into BOTH copies, and builds from the temp copies. The vendored file is
 * never touched, and nothing behind AME_WINDOW_TEST can reach a shipped build.
 *
 * BOTH SIDES OF THE WINDOW MUST BE WIDENED. A writer-side sleep alone (after
 * the status flip, before the push) proves nothing: by then the reader is
 * already blocked in ma_device_op_queue_next(BLOCKING), and the push wakes it
 * with a valid pOp. That version was built and run first; it survives, and it
 * would have been reported as "no bug" if the trace had not been checked. The
 * reader needs a sleep before its status read as well, so it arrives inside the
 * window instead of after it closes.
 *
 * THE INSTRUMENT MUST BE ARMED. Two silent no-ops were produced while
 * developing this probe - a git merge that reported no conflicts because it had
 * failed on a missing user.email, and three builds that "widened" a window
 * behind an #ifdef that was never defined. Both look exactly like a passing
 * gate. The driver therefore asserts, before believing any result, that the
 * unguarded copy really lost the guard and that both widening hunks are present
 * exactly once in each copy.
 *
 * Build: tools/probes/ma_uninit_window_probe.sh          (does all of the above)
 * Run:   tools/probes/ma_uninit_window_probe.sh
 *
 * The driver also prints a direct build/run line for a single variant, which is
 * what a reporter needs when filing this upstream. PROBE_MINIAUDIO_H must name
 * the header under test:
 *
 *   printf '#define PROBE_MINIAUDIO_H "%s"\n#include "%s"\n' HEADER $PWD/tools/probes/ma_uninit_window_probe.c > tu.c
 *   cc -O1 -g -DAME_WINDOW_TEST tu.c -o probe -lpthread -ldl -lm && ./probe 50
 *
 * Exit codes: 0 survived every round, 2 device init failed, 3 device start
 * failed. A fault is the fault, and the driver reads it from the signal.
 *
 * Nothing here is part of the engine build; see tools/probes/README.txt.
 */
#ifndef PROBE_MINIAUDIO_H
#error "define PROBE_MINIAUDIO_H to the miniaudio.h under test (the driver does this)"
#endif

#define MINIAUDIO_IMPLEMENTATION
#include PROBE_MINIAUDIO_H

#include <stdio.h>
#include <stdlib.h>

int main(int argc, char **argv) {
    const int rounds = argc > 1 ? atoi(argv[1]) : 50;
    /* The null backend keeps this runnable on a runner with no audio device,
     * which is the same configuration CI takes when it falls back. */
    const ma_device_backend_config null_only[1] = { { ma_device_backend_null, NULL } };
    int r;

    if (rounds < 1) {
        fprintf(stderr, "usage: %s [rounds]\n", argv[0]);
        return 2;
    }

    for (r = 0; r < rounds; r++) {
        ma_device_config cfg = ma_device_config_init(ma_device_type_playback);
        cfg.playback.format        = ma_format_f32;
        cfg.playback.channels      = 2;
        cfg.sampleRate             = 48000;
        cfg.periodSizeInFrames     = 256;   /* short period: the teardown races */
        cfg.contextConfig.pBackends    = null_only;
        cfg.contextConfig.backendCount = 1;

        ma_device dev;
        ma_result res = ma_device_init(&cfg, &dev);
        if (res != MA_SUCCESS) {
            fprintf(stderr, "PROBE: INIT-FAILED r%d %s\n", r, ma_result_description(res));
            return 2;
        }
        res = ma_device_start(&dev);
        if (res != MA_SUCCESS) {
            fprintf(stderr, "PROBE: START-FAILED r%d %s\n", r, ma_result_description(res));
            ma_device_uninit(&dev);
            return 3;
        }
        /* The whole probe is this call. Every round is a fresh device, so a
         * fault names its round the way the quiescence stress learned to. */
        fprintf(stderr, "r%d:", r);
        fflush(stderr);
        ma_device_uninit(&dev);
        fprintf(stderr, " ok\n");
        fflush(stderr);
    }

    printf("PROBE: SURVIVED %d rounds\n", rounds);
    return 0;
}
