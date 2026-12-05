#define _POSIX_C_SOURCE 200809L
/* tests — the OBJ loader's READ verdict (src/obj.c).
 *
 * WHY THIS FILE EXISTS. ame_obj_load_file() takes the file's SIZE from
 * ftell() and then reads exactly that many bytes. The SIZE is not proof
 * that the bytes arrived: the file can shrink between the two, a network
 * filesystem can deliver less than it promised, and a device can fail
 * mid-read. The loader used to ignore both the count fread() returns and
 * the error flag it sets, so a short read was parsed as if it were the
 * whole file - a truncated mesh, reported as a SUCCESSFUL load.
 *
 * audio.c, save.c, settings.c and tilemap.c all check. This loader did
 * not, and the check could not be reached from the ordinary suite: a
 * short read needs a read that fails, and the ordinary suite reads real
 * files, which arrive whole.
 *
 * So the fault is INJECTED, the way tests/test_save_fault.c injects a
 * failing replace() and a failing malloc(): the loader's own source is
 * compiled into this binary with fread() replaced by one that can come
 * back short or fail. Nothing outside this file is touched, and the
 * engine's own loader is what is under test.
 */
#include <ame/error.h>
#include <ame/fs.h>
#include <ame/mesh.h>
#include <ame/obj.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef _WIN32
#include <fcntl.h>
#include <unistd.h>
#endif

/* --- the injected fault ---------------------------------------------------- */

/* 0 = no injection. Otherwise the injected fread() delivers at most this
 * many BYTES and reports that many, the way a stream that ends early
 * does. */
static size_t short_read_bytes;
/* 1 = the read FAILS. POSIX only: the stream's descriptor is swapped for
 * a directory's before the read, so the read itself fails with EISDIR and
 * the stream's error flag is set - a real failure, produced by the real
 * libc. */
static int read_fails;

#ifndef _WIN32
/* A directory descriptor, opened once, for the failing read. */
static int dir_fd = -1;
#endif

static size_t injected_fread(void *ptr, size_t size, size_t nmemb, FILE *stream)
{
    if (read_fails) {
#ifndef _WIN32
        /* Put a directory under the stream's descriptor, then seek past
         * anything the stdio buffer already holds. The read then fails for
         * real, with EISDIR, and libc sets the stream's error flag - which
         * is exactly what the loader has to look at.
         *
         * The seek matters: a small read can be served from the buffer the
         * loader's own fseek/ftell left behind, and then the descriptor is
         * never touched and no error happens at all. Seeking past the
         * buffer forces the read down to the device.
         *
         * The descriptor stays valid, so fclose() still succeeds and the
         * failure is attributable to the READ, not to the close. */
        if (dir_fd >= 0 && dup2(dir_fd, fileno(stream)) >= 0) {
            fseek(stream, 1L << 30, SEEK_SET);
            clearerr(stream);
            return fread(ptr, size, nmemb, stream);
        }
#endif
        return 0;
    }
    if (short_read_bytes) {
        size_t want = size * nmemb;
        if (want > short_read_bytes)
            want = short_read_bytes;
        if (want < size)
            want = size;
        return fread(ptr, size, want / size, stream);
    }
    return fread(ptr, size, nmemb, stream);
}

#define fread injected_fread
#include "../src/obj.c"
#undef fread

/* --- the fixture ----------------------------------------------------------- */

/* A complete, VALID obj file: three vertices, one face, and one more
 * vertex AFTER the face - so that a cut at the end of the face still
 * leaves a valid obj. A cut that leaves no face would fail the parse for
 * an unrelated reason ("obj has no triangles"), and the test would then
 * be measuring the parser instead of the read. */
static const char *CUBE_OBJ =
    "v 0.000000 0.000000 0.000000\n"
    "v 1.000000 0.000000 0.000000\n"
    "v 0.000000 1.000000 0.000000\n"
    "f 1 2 3\n"
    "v 5.000000 5.000000 5.000000\n";

/* The length of the fixture up to and including the face line. */
#define CUBE_OBJ_FACE_BYTES 95

#define TMP_OBJ "ame_obj_fault_tmp.obj"

static int write_tmp(const char *text)
{
    FILE *f = fopen(TMP_OBJ, "wb");
    if (!f)
        return -1;
    size_t n = strlen(text);
    if (fwrite(text, 1, n, f) != n) {
        fclose(f);
        return -1;
    }
    return fclose(f) == 0 ? 0 : -1;
}

int main(void)
{
    printf("=== test_obj_fault ===\n");

#ifndef _WIN32
    dir_fd = open("/tmp", O_RDONLY | O_DIRECTORY);
    if (dir_fd < 0) {
        printf("FAIL\n    cannot open a directory for the failing read\n");
        fflush(stdout);
        return 1;
    }
#endif
    if (write_tmp(CUBE_OBJ) != 0) {
        printf("FAIL\n    cannot write the fixture\n");
        fflush(stdout);
        return 1;
    }

    /* CASE 1: the read comes back SHORT, with no error. The file is
     * complete on disk; the stream simply delivered less than the size
     * said. The old loader parsed the truncated text and reported
     * success. */
    printf("  case %-40s", "a short read is not a successful load");
    {
        /* The cut lands on a COMPLETE face line, so the truncated text is
         * still a valid obj - one triangle. Without the check the loader
         * parsed it and reported SUCCESS: a truncated mesh, loaded as if
         * it were the whole file. */
        short_read_bytes = CUBE_OBJ_FACE_BYTES;
        read_fails = 0;
        ame_mesh mesh;
        int r = ame_obj_load_file(TMP_OBJ, &mesh);
        short_read_bytes = 0;
        if (r == 0) {
            printf("FAIL\n    a truncated file was accepted (r == 0)\n");
            fflush(stdout);
            return 1;
        }
        if (ame_last_error_code() != AME_ERR_FILE_READ) {
            printf("FAIL\n    error code is %s, expected FILE_READ\n",
                   ame_error_name(ame_last_error_code()));
            fflush(stdout);
            return 1;
        }
        ame_mesh_free(&mesh);
        printf("ok\n");
        fflush(stdout);
    }

    /* CASE 2: the read FAILS outright - the stream's error flag is set.
     * The old loader saw a zero-length buffer, parsed it as an empty
     * obj, and blamed the MESH for a read that never happened.
     *
     * POSIX only: the injection swaps the stream's descriptor for a
     * directory's, which has no POSIX spelling on Windows. */
    printf("  case %-40s", "a failed read is not a successful load");
    {
#ifndef _WIN32
        read_fails = 1;
        ame_mesh mesh;
        int r = ame_obj_load_file(TMP_OBJ, &mesh);
        read_fails = 0;
        if (r == 0) {
            printf("FAIL\n    an unreadable file was accepted (r == 0)\n");
            fflush(stdout);
            return 1;
        }
        if (ame_last_error_code() != AME_ERR_FILE_READ) {
            printf("FAIL\n    error code is %s, expected FILE_READ\n",
                   ame_error_name(ame_last_error_code()));
            fflush(stdout);
            return 1;
        }
        ame_mesh_free(&mesh);
        printf("ok\n");
#else
        printf("skipped (POSIX only)\n");
#endif
        fflush(stdout);
    }

    /* CASE 3: the UNINJECTED path still works. A file that arrives whole
     * must still load - the check must not reject the good case. */
    printf("  case %-40s", "a whole file still loads");
    {
        ame_mesh mesh;
        int r = ame_obj_load_file(TMP_OBJ, &mesh);
        if (r != 0) {
            printf("FAIL\n    a complete file was rejected (r == %d, %s)\n",
                   r, ame_last_error_detail());
            fflush(stdout);
            return 1;
        }
        if (mesh.vert_count != 3 || mesh.idx_count != 3) {
            printf("FAIL\n    %d verts / %d indices, expected 3 / 3\n",
                   mesh.vert_count, mesh.idx_count);
            fflush(stdout);
            return 1;
        }
        ame_mesh_free(&mesh);
        printf("ok\n");
        fflush(stdout);
    }

    remove(TMP_OBJ);
#ifndef _WIN32
    if (dir_fd >= 0)
        close(dir_fd);
#endif
    printf("== test_obj_fault: all checks passed ==\n");
    return 0;
}
