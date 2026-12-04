/* miniaudio implementation TU (single-header library, see AME-VENDOR.txt).
 *
 * Exactly one .c in the whole engine defines MINIAUDIO_IMPLEMENTATION; the
 * backend (src/audio_backend_miniaudio.c) only includes the header. No
 * configuration macros are set - the vendor is stock, so the vendor file's
 * "no local changes" claim stays true and upstream diffs stay reviewable. */
#define MINIAUDIO_IMPLEMENTATION
#include "miniaudio.h"
