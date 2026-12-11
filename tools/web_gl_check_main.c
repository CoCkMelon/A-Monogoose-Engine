/* tools/web_gl_check_main.c - S3 of the Emscripten removal (#241).
 *
 * Every GL entry point the renderer REQUIRES must resolve on the
 * wasm32-wasi/SDLop target. There, nothing links GL and SDL's own
 * SDL_GL_GetProcAddress is context-gated (under the node runner the
 * dummy video driver has no GL at all): the callable pointers are SDLop's
 * GENERATED trampolines, and the plan's getter is the table lookup behind
 * them - SDLOP_WebGLGetProcAddress(), context-free by construction.
 * That is the function the web bootstrap will inject into
 * rp_set_gl_loader(), so this checks the exact resolution the renderer
 * will see. A name the generator does not know returns NULL - visible
 * here as one MISSING line instead of a black canvas three layers up.
 *
 * The name list is NOT copied: it includes src/internal/rp_gl_funcs.h,
 * the exact table render.c declares and loads. A renderer addition lands
 * in this check the moment it compiles.
 *
 * Built as a wasi reactor with -mexec-model=reactor and
 * -Wl,--export=__main_void (the test_ring shape in SDLop's own web
 * tests): run_node_test.mjs calls the plain C entry directly. */
#include <stdio.h>

#include "internal/rp_gl_funcs.h"

/* SDLop's generated WebGL glue (tools/gen_webgl.py <- webgl_api.def):
 * name -> trampoline, NULL for a name the def does not carry. */
extern void *SDLOP_WebGLGetProcAddress(const char *name);

int main(void) {
    int total = 0, missing = 0;

#define AME_GL_CHECK(NAME, fn)                                                 \
    total += 1;                                                                \
    if (!SDLOP_WebGLGetProcAddress("gl" #fn)) {                                \
        printf("MISSING gl%s\n", #fn);                                         \
        missing += 1;                                                          \
    }
    AME_GL_FUNCS(AME_GL_CHECK)
#undef AME_GL_CHECK

    printf("gl procs resolved through SDLOP_WebGLGetProcAddress: %d/%d\n",
           total - missing, total);
    return missing ? 1 : 0;
}
