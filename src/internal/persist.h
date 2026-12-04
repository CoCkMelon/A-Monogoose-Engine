/* Internal persistence helpers shared by settings and saves. These operate
 * only on caller-validated values, and are not public engine APIs. */
#ifndef AME_INTERNAL_PERSIST_H
#define AME_INTERNAL_PERSIST_H
#include <stdbool.h>
#include <stdatomic.h>
#include <time.h>
#include <ame/fs.h>
#include <errno.h>
#include <float.h>
#include <locale.h>
#include <stdio.h>
#include <string.h>
#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#include <sys/stat.h>
#endif

/* Strings later serialized as TOML must be valid UTF-8. */
static bool ame_persist_valid_utf8(const char *s) {
    const unsigned char *p = (const unsigned char *)s;
    while (*p) {
        unsigned char a = *p++;
        if (a < 0x80)
            continue;
        unsigned char b = *p;
        if (!b)
            return false;
        ++p;
        if (a >= 0xc2 && a <= 0xdf) {
            if ((b & 0xc0) != 0x80)
                return false;
            continue;
        }
        if ((b & 0xc0) != 0x80 || (a == 0xe0 && b < 0xa0) || (a == 0xed && b >= 0xa0) ||
            (a == 0xf0 && b < 0x90) || (a == 0xf4 && b >= 0x90))
            return false;
        unsigned char c = *p;
        if (!c || (c & 0xc0) != 0x80)
            return false;
        ++p;
        if (a >= 0xe0 && a <= 0xef)
            continue;
        if (a < 0xf0 || a > 0xf4)
            return false;
        unsigned char d = *p;
        if (!d || (d & 0xc0) != 0x80)
            return false;
        ++p;
    }
    return true;
}

/* TOML 1.0 basic strings: escape ASCII controls and quotes. */
static inline void ame_persist_write_quoted(FILE *f, const char *s) {
    fputc('"', f);
    for (const unsigned char *p = (const unsigned char *)s; *p; ++p) {
        if (*p == '"' || *p == '\\') {
            fputc('\\', f);
            fputc(*p, f);
        } else if (*p < 0x20 || *p == 0x7f)
            fprintf(f, "\\u%04x", (unsigned)*p);
        else
            fputc(*p, f);
    }
    fputc('"', f);
}

/* Returns a TOML float spelling into caller storage; no process locale change. */
static bool ame_persist_format_float(char *out, size_t cap, double value) {
    char raw[128], fixed[128];
    int n = snprintf(raw, sizeof raw, "%.*g", DBL_DECIMAL_DIG, value);
    if (n < 0 || (size_t)n >= sizeof raw)
        return false;
    const char *point = localeconv()->decimal_point;
    char *found = point && *point ? strstr(raw, point) : NULL;
    if (found && strcmp(point, ".")) {
        size_t before = (size_t)(found - raw), plen = strlen(point), after = strlen(found + plen);
        if (before + 1 + after >= sizeof fixed)
            return false;
        memcpy(fixed, raw, before);
        fixed[before] = '.';
        memcpy(fixed + before + 1, found + plen, after + 1);
    } else
        memcpy(fixed, raw, (size_t)n + 1);
    bool suffix = !strchr(fixed, '.') && !strchr(fixed, 'e') && !strchr(fixed, 'E');
    size_t len = strlen(fixed);
    if (len + (suffix ? 2u : 0u) >= cap)
        return false;
    memcpy(out, fixed, len);
    if (suffix) {
        out[len++] = '.';
        out[len++] = '0';
    }
    out[len] = '\0';
    return true;
}
static inline bool ame_persist_write_float(FILE *f, double value) {
    char buf[128];
    return ame_persist_format_float(buf, sizeof buf, value) && fputs(buf, f) >= 0;
}

/* Never truncate an existing temp. Older Windows msvcrt may ignore fopen x. */
static FILE *ame_persist_open_exclusive_temp(const char *path) {
#ifdef _WIN32
    int fd = _open(path, _O_WRONLY | _O_CREAT | _O_EXCL | _O_BINARY, _S_IREAD | _S_IWRITE);
    if (fd < 0)
        return NULL;
    FILE *f = _fdopen(fd, "wb");
    if (!f) {
        int saved = errno;
        _close(fd);
        remove(path);
        errno = saved;
    }
    return f;
#else
    return fopen(path, "wbx");
#endif
}

/* Create a fresh same-directory temp; never delete/overwrite another attempt.
 * Time is a collision-reduction hint, not a security token. O_EXCL is the
 * actual protection. Each translation unit may have its own counter: cross-
 * module/process collisions are retried. Callers must still serialize writes
 * to the same destination and avoid changing the pref path while writing. */
#define AME_PERSIST_TEMP_ATTEMPTS 128
static FILE *ame_persist_open_temp(const char *path, char *raw, size_t raw_size,
                                   char *resolved, size_t resolved_size) {
    static atomic_uint serial = 0;
    const unsigned long long stamp = (unsigned long long)time(NULL);
    for (unsigned i = 0; i < AME_PERSIST_TEMP_ATTEMPTS; ++i) {
        unsigned nonce = atomic_fetch_add_explicit(&serial, 1, memory_order_relaxed);
        int n = snprintf(raw, raw_size, "%s.tmp.%llx.%x", path, stamp, nonce);
        if (n < 0 || (size_t)n >= raw_size ||
            !ame_fs_write_path(raw, resolved, resolved_size)) {
            errno = ENAMETOOLONG;
            return NULL;
        }
        FILE *f = ame_persist_open_exclusive_temp(resolved);
        if (f)
            return f;
        if (errno != EEXIST)
            return NULL;
    }
    errno = EEXIST; /* bounded, no foreign temp removed */
    return NULL;
}

#endif
