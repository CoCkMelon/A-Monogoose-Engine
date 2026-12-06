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
 *
 * WHY THE WALK LIVES HERE, AND NOT IN audio.c.
 *
 * The bound is only half the contract. The other half is what the loader
 * does with a size it REFUSES: it must STOP, leaving the file position
 * exactly where the offending chunk's header ended - not past EOF, and
 * not rewound onto the header it just read.
 *
 * That is observable, but only if the test can see the file position. So
 * the walk itself lives here, in this header, as ame_wav_scan(): the
 * loader calls it, and so can a test that owns the FILE*. The test then
 * asserts where the walk STOPPED.
 *
 * This matters because the defect is PLATFORM-SHAPED, and a test that
 * only checks the loader's RETURN VALUE cannot see it off the platform
 * where it bites:
 *
 *   - on a 32-bit `long` (LLP64 Windows, ILP32 Linux/Android) the old
 *     code seeked BACKWARD by 8 bytes, onto the header it had just read,
 *     and the walk never ended - a HANG;
 *   - on LP64 (every CI runner) the same size is a 4 GB FORWARD seek,
 *     which fseek accepts; the next fread returns 0 bytes, the walk
 *     breaks, and the loader returns NULL - the SAME observable result
 *     as the fixed code.
 *
 * So "the loader returns NULL" is vacuous on LP64: the old code passes it
 * too. "The walk stopped at byte N" is not: the old code leaves the
 * position ~4 GB past EOF on LP64, and rewinds on a 32-bit `long`. One
 * assertion, true on every ABI, that fails for the old code on every
 * ABI.
 */
#ifndef AME_AUDIO_WAV_H
#define AME_AUDIO_WAV_H

#include <stdint.h>
#include <stdio.h>
#include <string.h>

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

/* What the chunk walk found. `data_at` is the file offset of the 'data'
 * chunk's payload, or -1 when no data chunk was reached. */
typedef struct ame_wav_info {
    uint16_t fmt;       /* 1 = PCM */
    uint16_t channels;  /* 1 or 2 */
    uint16_t bits;      /* 16 */
    uint32_t rate;      /* samples/second */
    uint32_t data_bytes;
    long data_at;
} ame_wav_info;

/* Walks the RIFF chunk list of an open WAV file.
 *
 * Reads the 12-byte RIFF/WAVE header itself, then the chunks. Returns 1
 * when a 'data' chunk was found (the other fields are then filled in),
 * 0 when the walk ended without one - which includes the case of a chunk
 * size this loader refuses.
 *
 * THE FILE POSITION IS THE POINT. On return the position is exactly where
 * the walk stopped:
 *
 *   - a chunk the loader does not know is SKIPPED, so the position moves
 *     forward by that chunk's (bounded) size;
 *   - a chunk whose size is REFUSED stops the walk, and the position is
 *     left exactly at the end of that chunk's 8-byte header - not past
 *     EOF, and not rewound;
 *   - the 'data' chunk stops the walk, with the position at the start of
 *     its payload.
 *
 * It never moves BACKWARD, on any ABI. That is the whole point of the
 * bound in ame_wav_chunk_skip(): the seek offset is a `long`, and a
 * `long` is 32 bits on LLP64 and ILP32.
 */
static inline int ame_wav_scan(FILE *f, ame_wav_info *out)
{
    uint16_t fmt = 0, channels = 0, bits = 0;
    uint32_t rate = 0, data_bytes = 0;
    long data_at = -1;

    /* the RIFF/WAVE header, before any chunk */
    uint8_t rhdr[12];
    if (fread(rhdr, 1, sizeof rhdr, f) != sizeof rhdr
        || memcmp(rhdr, "RIFF", 4) != 0 || memcmp(rhdr + 8, "WAVE", 4) != 0) {
        out->fmt = 0; out->channels = 0; out->bits = 0;
        out->rate = 0; out->data_bytes = 0; out->data_at = -1;
        return 0;
    }

    for (;;) {
        uint8_t ch[8];
        size_t got = fread(ch, 1, sizeof ch, f);
        if (got != sizeof ch)
            break;
        uint32_t sz = (uint32_t)(ch[4] | (ch[5] << 8) | (ch[6] << 16)
                                 | ((uint32_t)ch[7] << 24));
        if (!memcmp(ch, "fmt ", 4) && sz >= 16 && sz <= 64) {
            uint8_t fmtb[64] = { 0 };
            if (fread(fmtb, 1, sz, f) != sz)
                break; /* truncated fmt chunk */
            fmt = (uint16_t)(fmtb[0] | (fmtb[1] << 8));
            channels = (uint16_t)(fmtb[2] | (fmtb[3] << 8));
            rate = (uint32_t)(fmtb[4] | (fmtb[5] << 8) | (fmtb[6] << 16)
                              | ((uint32_t)fmtb[7] << 24));
            bits = (uint16_t)(fmtb[14] | (fmtb[15] << 8));
            if (sz & 1) {
                int pad = fgetc(f); /* chunks are word-aligned */
                (void)pad; /* clang -Wunused-result: consume explicitly */
            }
            continue;
        }
        if (!memcmp(ch, "data", 4)) {
            data_bytes = sz;
            data_at = ftell(f);
            break;
        }
        /* An unknown chunk: skip it, word-aligned. A size this loader
         * refuses STOPS the walk here - the position stays where it is,
         * which is the end of the 8-byte header just read. */
        {
            uint32_t skip = 0;
            if (!ame_wav_chunk_skip(sz, &skip))
                break; /* malformed size: stop walking chunks */
            if (fseek(f, (long)skip, SEEK_CUR) != 0)
                break;
        }
    }

    out->fmt = fmt;
    out->channels = channels;
    out->bits = bits;
    out->rate = rate;
    out->data_bytes = data_bytes;
    out->data_at = data_at;
    return data_at >= 0;
}

#endif /* AME_AUDIO_WAV_H */
