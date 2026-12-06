/* src/fs.c - the pref-path wrap implementation (see include/ame/fs.h).
 * stdio + POSIX/Win32 dir calls only: the engine core never sees SDL;
 * APK-asset extraction and SDL_GetPrefPath arrive via ame_fs_set_ops().
 */
#include "ame/fs.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>

#ifdef __EMSCRIPTEN__
#include <emscripten.h>
typedef struct {
    void (*callback)(int, void *);
    void *user;
} ame_fs_sync_request;

/* Kept in the WASM export table so the JS callback can hand ownership of the
 * request back to C. Release it before invoking user code, including when a
 * callback starts the next sync. */
EMSCRIPTEN_KEEPALIVE void ame_fs_web_complete(void *opaque, int ok)
{
    ame_fs_sync_request *req = opaque;
    void (*callback)(int, void *) = req->callback;
    void *user = req->user;
    free(req);
    if (callback)
        callback(ok, user);
}

/* IDBFS must have been mounted and populated by the app before first use.
 * A successful sync of MEMFS would be a false promise of browser persistence,
 * so check the actual pref-path mount before calling the global FS sync. */
EM_JS(void, ame_fs_web_sync, (const char *pref, void *request), {
    var completed = false;
    function done(ok) {
        if (completed) return;
        completed = true;
        _ame_fs_web_complete(request, ok);
    }
    if (Module.ameFsSyncBusy) { done(0); return; }
    try {
        var node = FS.lookupPath(UTF8ToString(pref)).node;
        if (typeof IDBFS === 'undefined' || !node.mount || node.mount.type !== IDBFS) {
            done(0);
            return;
        }
        Module.ameFsSyncBusy = true;
        FS.syncfs(false, function(err) {
            Module.ameFsSyncBusy = false;
            done(err ? 0 : 1);
        });
    } catch (e) {
        Module.ameFsSyncBusy = false;
        done(0);
    }
});
#endif

#ifdef _WIN32
#include <windows.h>
#include <direct.h>
#include <sys/stat.h>
#define AME_MKDIR(p) _mkdir(p)
#define AME_STAT _stat
/* MSVC's UCRT deprecates fopen in favour of fopen_s, which under -Werror is a
 * hard error on the windows clang job. Same reasoning as AME_COPY_N in
 * debug_watch.c: shim the one call rather than define _CRT_SECURE_NO_WARNINGS,
 * which would hide every genuinely unsafe use the deprecation exists to flag.
 * fopen_s wants an extra out-parameter and returns an errno_t, so wrap it to
 * keep the two call sites unchanged and the POSIX shape intact. */
static FILE *ame_fopen_shim(const char *path, const char *mode) {
    FILE *f = NULL;
    return fopen_s(&f, path, mode) == 0 ? f : NULL;
}
#define AME_FOPEN(p, m) ame_fopen_shim((p), (m))
#ifndef __MINGW32__
/* MSVC's UCRT deprecates getenv in favour of _dupenv_s, which under -Werror is
 * a hard error on the windows clang job (src/fs.c:119, reading AME_PREF_PATH).
 * _dupenv_s returns a CALLER-OWNED COPY that must be free()d, so it cannot
 * stand in for getenv's borrowed pointer without changing the call site's
 * lifetime contract - the value here is read, measured with strlen and then
 * copied out, never retained. Duplicate into a static buffer instead: the
 * lookup happens once per pref-path resolution, the buffer is bounded, and the
 * caller still gets a plain const char * it does not own. Not
 * _CRT_SECURE_NO_WARNINGS, for the reason given at AME_FOPEN.
 *
 * NOT RE-ENTRANT, and deliberately so: there is one static buffer, so two
 * concurrent ame_fs_pref_path() calls on this path would race on it. That is
 * safe today because pref-path resolution happens once at startup, before any
 * engine thread exists, and the value is copied out rather than retained. The
 * POSIX branch below has the same one-value-at-a-time shape (getenv returns a
 * pointer into the environment block, which a concurrent setenv can
 * invalidate), so this shim does not make the contract worse - but if
 * ame_fs_pref_path() ever gains a caller on a worker thread, this needs a
 * caller-supplied buffer or a lock first. Do not widen the call sites without
 * fixing it. */
static char g_env_buf[4096];
static const char *ame_getenv_shim(const char *name) {
    char *v = NULL;
    size_t len = 0;
    if (_dupenv_s(&v, &len, name) != 0 || !v)
        return NULL;
    if (len >= sizeof g_env_buf)
        len = sizeof g_env_buf - 1;
    memcpy(g_env_buf, v, len);
    g_env_buf[len] = '\0';
    free(v);
    return g_env_buf;
}
#define AME_GETENV(n) ame_getenv_shim((n))
#else
/* MinGW-w64 declares _dupenv_s in its headers but its default msvcrt runtime
 * does not export it, so this file compiles and then every example fails to
 * link with "undefined reference to `__imp__dupenv_s'". MinGW's gcc does not
 * deprecate getenv in the first place - that is an MSVC/UCRT rule - so MinGW
 * takes the plain path, exactly as it did before the shim existed. Note the
 * asymmetry with AME_FOPEN just above: fopen_s DOES link under MinGW, which is
 * why the windows-cross job was green with that shim and only this one broke
 * it. Same _WIN32 && !__MINGW32__ predicate render.c uses for D12. */
#define AME_GETENV(n) getenv((n))
#endif
#else
#include <sys/stat.h>
#include <sys/types.h>
#define AME_MKDIR(p) mkdir((p), 0777)
#define AME_STAT stat
#define AME_FOPEN(p, m) fopen((p), (m))
#define AME_GETENV(n) getenv((n))
#endif

static ame_fs_ops g_ops; /* zeroed = builtin */

void ame_fs_set_ops(const ame_fs_ops *ops)
{
    if (ops)
        g_ops = *ops;
    else {
        ame_fs_ops empty = { 0 };
        g_ops = empty;
    }
}

static int is_abs(const char *p)
{
    if (!p || !p[0])
        return 0;
    if (p[0] == '/')
        return 1;
#ifdef _WIN32
    if (p[0] == '\\')
        return 1;
    if (p[0] && p[1] == ':')
        return 1;
#endif
    return 0;
}

static int exists(const char *p)
{
    FILE *f = AME_FOPEN(p, "rb");
    if (!f)
        return 0;
    fclose(f);
    return 1;
}

static int is_dir(const char *p)
{
    struct AME_STAT st;
    if (AME_STAT(p, &st) != 0)
        return 0;
#ifdef _WIN32
    return (st.st_mode & _S_IFDIR) != 0;
#else
    return S_ISDIR(st.st_mode);
#endif
}

/* mkdir -p; existing dirs are fine. */
static int mkpath(const char *dir)
{
    if (!dir || !dir[0])
        return 0;
    char tmp[1024];
    if (snprintf(tmp, sizeof(tmp), "%s", dir) >= (int)sizeof(tmp))
        return -1;
    char *start = tmp;
#ifdef _WIN32
    if (start[0] && start[1] == ':') {
        start += 2;
        /* "C:" is a VOLUME, not a directory: skip the separator that follows
         * the drive too. Otherwise the walk below stops at the bare "C:",
         * mkdir fails there, and we return -1 having created NOTHING (#249).
         * Invisible until now because every caller's first segment was a
         * directory that already existed - on Linux /tmp, on Windows the
         * hand-written fixtures' own shallow dirs. */ 
        if (*start == '/' || *start == '\\')
            start++;
    }
#endif
    for (char *s = start; *s; s++) {
#ifdef _WIN32
        if (*s != '/' && *s != '\\')
            continue;
#else
        if (*s != '/')
            continue;
#endif
        char sep = *s;
        *s = '\0';
        if (tmp[0] && !is_dir(tmp) && AME_MKDIR(tmp) != 0 && !is_dir(tmp))
            return -1;
        *s = sep;
    }
    if (tmp[0] && !is_dir(tmp) && AME_MKDIR(tmp) != 0 && !is_dir(tmp))
        return -1;
    return 0;
}

const char *ame_fs_pref_path(void)
{
    /* rebuilt per call so ame_fs_set_ops() takes effect immediately;
     * providers (SDL bootstrap) cache their own expensive lookup.
     * Thread-local: logic and render threads both resolve paths and
     * must not race on the scratch buffer (2026-11-14 hunt). */
    static _Thread_local char cache[1024];
    const char *base = NULL;
    if (g_ops.pref_path)
        base = g_ops.pref_path();
    if (!base || !base[0])
        base = AME_GETENV("AME_PREF_PATH");
    if (!base || !base[0])
        base = "./";
    size_t n = strlen(base);
    if (n >= sizeof(cache))
        n = sizeof(cache) - 1;
    memcpy(cache, base, n);
    cache[n] = '\0';
    if (n == 0 || cache[n - 1] != '/') {
        if (n + 1 < sizeof(cache)) {
            cache[n] = '/';
            cache[n + 1] = '\0';
        }
    }
    return cache;
}

static const char *join_pref(const char *rel, char *buf, size_t n)
{
    const char *pref = ame_fs_pref_path();
    if (snprintf(buf, n, "%s%s", pref, rel) >= (int)n)
        return NULL;
    return buf;
}

static void parent_of(const char *path, char *dir, size_t n)
{
    dir[0] = '\0';
    if (snprintf(dir, n, "%s", path) >= (int)n)
        return;
    char *slash = strrchr(dir, '/');
#ifdef _WIN32
    char *bs = strrchr(dir, '\\');
    if (bs && (!slash || bs > slash))
        slash = bs;
#endif
    if (slash)
        *slash = '\0';
}

const char *ame_fs_read_path(const char *rel, char *buf, size_t n)
{
    if (!rel || !buf || !n)
        return NULL;
    if (is_abs(rel) || exists(rel)) {
        /* absolute, or cwd-relative: dev workflow, tests, host tools */
        if (snprintf(buf, n, "%s", rel) >= (int)n)
            return NULL;
        return buf;
    }
    if (join_pref(rel, buf, n) && exists(buf))
        return buf;
    if (g_ops.asset_to_file) { /* packaged asset (Android APK) */
        const char *pref = ame_fs_pref_path();
        char dst[1024];
        if (snprintf(dst, sizeof(dst), "%sassets/%s", pref, rel)
            < (int)sizeof(dst)) {
            if (!exists(dst)) {
                char dir[1024];
                parent_of(dst, dir, sizeof(dir));
                if (mkpath(dir) != 0 || g_ops.asset_to_file(rel, dst) != 0)
                    dst[0] = '\0';
            }
            if (dst[0]) {
                if (snprintf(buf, n, "%s", dst) >= (int)n)
                    return NULL;
                return buf;
            }
        }
    }
    /* nothing resolved: hand back cwd-relative for a clean caller error */
    if (snprintf(buf, n, "%s", rel) >= (int)n)
        return NULL;
    return buf;
}

const char *ame_fs_write_path(const char *rel, char *buf, size_t n)
{
    if (!rel || !buf || !n)
        return NULL;
    if (is_abs(rel)) {
        if (snprintf(buf, n, "%s", rel) >= (int)n)
            return NULL;
        return buf;
    }
    if (!join_pref(rel, buf, n))
        return NULL;
    char dir[1024];
    parent_of(buf, dir, sizeof(dir));
    mkpath(dir);
    return buf;
}

FILE *ame_fs_fopen(const char *rel, const char *mode)
{
    char buf[1024];
    const char *p;
    if (!mode)
        return NULL;
    if (mode[0] == 'r')
        p = ame_fs_read_path(rel, buf, sizeof(buf));
    else
        p = ame_fs_write_path(rel, buf, sizeof(buf));
    if (!p)
        return NULL;
    return AME_FOPEN(p, mode);
}

int ame_fs_replace_file(const char *tmp_path, const char *dst_path)
{
    char tmp[1024], dst[1024];
    if (!tmp_path || !tmp_path[0] || !dst_path || !dst_path[0]) {
        errno = EINVAL;
        return -1;
    }
    /* Resolve BOTH like writes: reads prefer cwd and may extract APK assets. */
    if (!ame_fs_write_path(tmp_path, tmp, sizeof tmp)
        || !ame_fs_write_path(dst_path, dst, sizeof dst)) {
        errno = ENAMETOOLONG;
        return -1;
    }
    if (strcmp(tmp, dst) == 0) {
        errno = EINVAL;
        return -1;
    }
#ifdef _WIN32
    if (!MoveFileExA(tmp, dst, MOVEFILE_REPLACE_EXISTING)) {
        errno = EIO; /* callers need success/failure, not a fabricated Win32 errno */
        return -1;
    }
    return 0;
#else
    return rename(tmp, dst) == 0 ? 0 : -1;
#endif
}

void ame_fs_sync(void (*callback)(int ok, void *user), void *user)
{
#ifdef __EMSCRIPTEN__
    ame_fs_sync_request *req = malloc(sizeof *req);
    if (!req) {
        if (callback) callback(0, user);
        return;
    }
    req->callback = callback;
    req->user = user;
    ame_fs_web_sync(ame_fs_pref_path(), req);
#else
    if (callback)
        callback(1, user); /* native has no browser-backed sync; not fsync */
#endif
}
