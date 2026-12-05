/* internal - the engine's ONE strict UTF-8 rule set (not installed).
 *
 * Two places in the engine care what valid UTF-8 is:
 *
 *   src/text.c             decodes text for layout and REPLACES an
 *                          ill-formed sequence with U+FFFD, which has no
 *                          glyph and so renders as the fallback box
 *                          (docs/text.txt).
 *   src/internal/persist.h rejects a string that is about to be written
 *                          as TOML.
 *
 * They agreed by accident until #208: the text decoder accepted
 * overlong encodings, UTF-16 surrogate halves and codepoints above
 * U+10FFFF, so "C1 81" laid out as a REAL 'A' while the persistence
 * validator rejected the same bytes. Same bytes, different verdicts,
 * depending on which door they came through. One rule set, one place.
 *
 * src/app_ime.c validates COMPOSED text with its own length-bounded
 * decoder (ime_decode_strict). It implements THE SAME RANGES - it
 * always did - but it takes (pointer, length) rather than a
 * NUL-terminated string, so it is a separate entry point rather than a
 * shared one. tests/test_text.c pins all three to the same oracle, so
 * the ranges cannot drift apart unnoticed.
 *
 * THE RULES (RFC 3629 / Unicode 5.2):
 *
 *   - 1 byte:  0x00..0x7F
 *   - 2 bytes: lead 0xC2..0xDF, then one 0x80..0xBF
 *   - 3 bytes: lead 0xE0..0xEF, then two 0x80..0xBF, with
 *       lead 0xE0 -> first continuation 0xA0..0xBF  (no overlong)
 *       lead 0xED -> first continuation 0x80..0x9F  (no surrogate half)
 *   - 4 bytes: lead 0xF0..0xF4, then three 0x80..0xBF, with
 *       lead 0xF0 -> first continuation 0x90..0xBF  (no overlong)
 *       lead 0xF4 -> first continuation 0x80..0x8F  (at most U+10FFFF)
 *
 * C0, C1, F5..FF, and a continuation byte in lead position are never
 * legal. The second byte's RANGE is what makes the encoding strict:
 * every excluded form is excluded by construction rather than by a test
 * after the fact.
 */
#ifndef AME_INTERNAL_UTF8_H
#define AME_INTERNAL_UTF8_H

#include <stddef.h>
#include <stdint.h>

/* Decode ONE codepoint from the NUL-terminated string `s`.
 *
 * On success: returns the codepoint (> 0) and stores its length in
 * `*len`.
 *
 * On failure: returns 0 and stores the length of the MAXIMAL SUBPART of
 * the ill-formed sequence in `*len` - the lead byte plus the
 * continuation bytes that could still have begun a valid sequence,
 * stopping at the first byte that cannot (Unicode 5.2, "Best Practices
 * for Using U+FFFD"). `*len` is always >= 1, so a caller that replaces
 * the sequence with U+FFFD always makes progress.
 *
 * The caller must not call this at the NUL terminator; `*len` is set to
 * 1 and 0 is returned there, which is safe but meaningless.
 *
 * Reads at most 4 bytes and NEVER past the NUL terminator: the
 * terminator is not a continuation byte, so it always ends a subpart.
 */
static inline uint32_t ame_utf8_decode_cstr(const char *s, size_t *len)
{
    const unsigned char *p = (const unsigned char *)s;
    const uint32_t c = *p;

    *len = 1;
    if (c == 0)
        return 0; /* end of string */
    if (c < 0x80u)
        return c; /* ASCII */

    /* The lead byte fixes the sequence length AND the range its second
     * byte must be in. Those ranges are what exclude the overlong
     * forms, the surrogate halves and the out-of-range codepoints. */
    unsigned need, lo, hi;
    if (c >= 0xC2u && c <= 0xDFu) {       /* 2-byte, U+0080..U+07FF */
        need = 2; lo = 0x80u; hi = 0xBFu;
    } else if (c == 0xE0u) {              /* 3-byte, no overlong */
        need = 3; lo = 0xA0u; hi = 0xBFu;
    } else if (c >= 0xE1u && c <= 0xECu) {
        need = 3; lo = 0x80u; hi = 0xBFu;
    } else if (c == 0xEDu) {              /* 3-byte, no surrogate half */
        need = 3; lo = 0x80u; hi = 0x9Fu;
    } else if (c >= 0xEEu && c <= 0xEFu) {
        need = 3; lo = 0x80u; hi = 0xBFu;
    } else if (c == 0xF0u) {              /* 4-byte, no overlong */
        need = 4; lo = 0x90u; hi = 0xBFu;
    } else if (c >= 0xF1u && c <= 0xF3u) {
        need = 4; lo = 0x80u; hi = 0xBFu;
    } else if (c == 0xF4u) {              /* 4-byte, at most U+10FFFF */
        need = 4; lo = 0x80u; hi = 0x8Fu;
    } else {
        /* Not a legal lead byte at all: a continuation byte in lead
         * position, C0/C1, or F5..FF. One byte, one replacement. */
        return 0;
    }

    /* Take the longest run of bytes that could still be part of a valid
     * sequence: the second byte must be in [lo,hi], the rest must be
     * continuation bytes (0x80..0xBF). */
    unsigned taken = 1;
    while (taken < need) {
        const unsigned char b = p[taken];
        if (taken == 1) {
            if (b < lo || b > hi)
                break;
        } else if ((b & 0xC0u) != 0x80u) {
            break;
        }
        taken++;
    }
    if (taken < need) {
        *len = taken; /* maximal subpart */
        return 0;
    }

    uint32_t cp;
    if (need == 2) {
        cp = ((c & 0x1Fu) << 6) | (uint32_t)(p[1] & 0x3Fu);
    } else if (need == 3) {
        cp = ((c & 0x0Fu) << 12) | ((uint32_t)(p[1] & 0x3Fu) << 6)
           | (uint32_t)(p[2] & 0x3Fu);
    } else {
        cp = ((c & 0x07u) << 18) | ((uint32_t)(p[1] & 0x3Fu) << 12)
           | ((uint32_t)(p[2] & 0x3Fu) << 6) | (uint32_t)(p[3] & 0x3Fu);
    }
    *len = need;
    return cp;
}

#endif /* AME_INTERNAL_UTF8_H */
