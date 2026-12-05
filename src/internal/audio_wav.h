/* internal - the WAV chunk-walk contract (not installed).
 *
 * audio_load_wav() walks the RIFF chunk list instead of trusting a
 * canonical 44-byte layout (a LIST/INFO chunk between fmt and data used
 * to parse garbage). Walking means SEEKING OVER chunks it does not know,
 * and the seek offset is the one place where this loader's behaviour
 * depends on the WIDTH OF `long`:
 *
 *   - the chunk size is a 32-bit field;
 *   - `fseek`'s offset is a `long`, which is 32 bits on LLP64 (Windows)
 *     and ILP32 (32-bit Linux/Android), and 64 bits on LP64.
 *
 * A corrupt size of 0xFFFFFFF8u cast to a 32-bit `long` is NEGATIVE
 * (-8), so `fseek(f, -8, SEEK_CUR)` moves BACKWARD onto the 8-byte chunk
 * header that was just read, and the walk never ends. The same size on
 * LP64 is a harmless 4 GB forward seek, which is why this only ever hung
 * on targets with a 32-bit `long` - and why running the loader on a
 * 64-bit CI runner cannot see it.
 *
 * So the bound lives HERE, as a rule that is testable on every target:
 * a chunk size is either rejected outright, or yields a skip that is a
 * small NON-NEGATIVE value representable in a 32-bit `long`, so the cast
 * can never sign-extend into a backward seek. 64 MiB is the same ceiling
 * the data chunk's payload already uses.
 */
#ifndef AME_AUDIO_WAV_H
#define AME_AUDIO_WAV_H

#include <stdint.h>

/* The largest chunk payload this loader will skip, in bytes. Matches
 * the ceiling already applied to the data chunk. */
#define AME_WAV_MAX_CHUNK_BYTES ((uint32_t)(64u << 20))

/* Decides how many bytes to skip for a chunk whose header says `sz`
 * bytes (RIFF chunks are word-aligned, so an odd size is followed by
 * one pad byte).
 *
 * Returns 1 when the size is one this loader may skip, and stores the
 * byte count in `*skip`. Returns 0 when the size is malformed: the
 * chunk must not be skipped at all, and the caller must treat the file
 * as untrustworthy rather than seek on a number it cannot trust.
 *
 * `*skip` is always <= AME_WAV_MAX_CHUNK_BYTES, so `(long)skip` is
 * non-negative on every ABI (LONG_MAX is 2 GiB where `long` is 32
 * bits). A zero-size chunk is legal and skips nothing - the header was
 * already consumed, so the walk still advances.
 */
static inline int ame_wav_chunk_skip(uint32_t sz, uint32_t *skip)
{
    /* Widen BEFORE adding: sz + (sz & 1) overflows uint32 for
     * sz == 0xFFFFFFFF (0xFFFFFFFF + 1). */
    uint64_t n = (uint64_t)sz + (uint64_t)(sz & 1u);
    if (n > (uint64_t)AME_WAV_MAX_CHUNK_BYTES)
        return 0; /* malformed: not a chunk this loader can trust */
    *skip = (uint32_t)n;
    return 1;
}

#endif /* AME_AUDIO_WAV_H */
