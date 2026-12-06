/* tools/web_audio_check_main.c — P2 of the web-audio plan (#266).
 *
 * The audio slice compiled for wasm32-wasi WITHOUT Emscripten, driven
 * end to end: create the web sink, submit known PCM, drain it back
 * through the exported function in deliberately awkward cadences, and
 * compare. This is the proof the C half of the web audio path is
 * toolchain-independent - the thing node --check cannot see.
 *
 * The channel cases exist because of the review's finding: the ring's
 * mask bug (pow2(frames) * channels is not a power of two for 3+ ch)
 * was latent behind a 1-2 channel check, and only a multi-channel case
 * exercising BOTH wrap boundaries would have caught it. */
#include <ame/audio.h>
#include <ame/audio_backend.h>
#include <stdio.h>
#include <string.h>

static int fails;

#define CHECK(cond, ...)                                              \
    do {                                                              \
        if (!(cond)) {                                                \
            printf("FAIL ");                                          \
            printf(__VA_ARGS__);                                      \
            printf("\n");                                             \
            fails++;                                                  \
        }                                                             \
    } while (0)

enum { N = 1000, PIECE = 7 }; /* PIECE deliberately divides nothing */

static void round_trip(int channels) {
    static float in[N * 8], out[N * 8], piece[PIECE * 8];
    ame_audio_backend *be =
        ame_audio_backend_create(AME_AUDIO_BACKEND_WEB, 48000, channels, 0);
    CHECK(be != NULL, "create(web, 48000, %d)", channels);
    if (!be)
        return;
    CHECK(ame_web_audio_channels() == channels,
          "channels() = %d, want %d", ame_web_audio_channels(), channels);
    for (int i = 0; i < N * channels; i++)
        in[i] = (float)((i * 13) % 997);
    CHECK(ame_audio_backend_submit(be, in, N), "submit(%d frames)", N);

    int got = 0;
    while (got < N) {
        int n = ame_web_audio_drain(piece, PIECE);
        if (n <= 0)
            break;
        memcpy(out + (size_t)got * channels, piece,
               (size_t)n * channels * sizeof(float));
        got += n;
    }
    CHECK(got == N, "drained %d of %d frames (%d ch)", got, N, channels);
    CHECK(memcmp(in, out, (size_t)N * channels * sizeof(float)) == 0,
          "round trip mismatch at %d ch", channels);

    /* underrun: the host gets zeros, not stale samples */
    memset(piece, 0x7f, sizeof piece);
    CHECK(ame_web_audio_drain(piece, PIECE) == 0, "underrun returned frames");
    for (int i = 0; i < PIECE * channels; i++)
        CHECK(piece[i] == 0.0f, "underrun tail not silence at %d", i);

    ame_audio_backend_destroy(be);
    CHECK(ame_web_audio_channels() == 0, "channels() alive after destroy");
}

int main(void) {
    round_trip(2); /* the mixer's shape */
    round_trip(6); /* 5.1: the ring-invariant case (#266 review) */
    round_trip(1); /* mono, the other legal mixer count */
    printf(fails ? "FAIL web_audio_check (%d)\n" : "PASS web_audio_check\n",
           fails);
    return fails ? 1 : 0;
}
