#include <SDL3/SDL.h>
#include <GLES3/gl3.h>
#include <stdio.h>

int main(void) {
    if (!SDL_Init(SDL_INIT_VIDEO)) { printf("init fail\n"); return 1; }
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_CORE);
    SDL_Window *w = SDL_CreateWindow("t", 64, 64, SDL_WINDOW_OPENGL | SDL_WINDOW_HIDDEN);
    if (!w) { printf("no window: %s\n", SDL_GetError()); return 1; }
    SDL_GLContext c = SDL_GL_CreateContext(w);
    if (!c) { printf("no ctx: %s\n", SDL_GetError()); return 1; }

    printf("GL_VERSION  : %s\n", (const char *)glGetString(GL_VERSION));
    printf("GL_RENDERER : %s\n", (const char *)glGetString(GL_RENDERER));
    printf("GLSL        : %s\n", (const char *)glGetString(GL_SHADING_LANGUAGE_VERSION));

    GLint major = 0;
    glGetIntegerv(GL_MAJOR_VERSION, &major);
    printf("GL_MAJOR_VERSION reported: %d\n", major);

    /* what the engine would need for a compute pass.
     * GL_COMPUTE_SHADER is an ENUM, and it is not defined by <GLES3/gl3.h>.
     * Hardcode its spec value (0x91B9) rather than include a newer header:
     * the point is to ask THIS context what it does with it. */
    const char *cs = "#version 430 core\nlayout(local_size_x=1) in;\nvoid main(){}\n";
    GLuint s = glCreateShader(0x91B9);
    glShaderSource(s, 1, &cs, NULL);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    printf("GL_COMPUTE_SHADER compile: %s\n", ok ? "ACCEPTED" : "REJECTED");
    char log[512];
    glGetShaderInfoLog(s, 512, NULL, log);
    if (log[0]) printf("driver says: %s\n", log);

    /* NOTE: glDispatchCompute is not even DECLARED by <GLES3/gl3.h>, the
     * header the engine builds against - the compiler rejected the line that
     * tried to reference it. Compute is absent at header level, not just at
     * runtime. */

    /* does asking for 4.3 core succeed on this box at all? */
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 4);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 3);
    SDL_Window *w2 = SDL_CreateWindow("t2", 64, 64, SDL_WINDOW_OPENGL | SDL_WINDOW_HIDDEN);
    SDL_GLContext c2 = w2 ? SDL_GL_CreateContext(w2) : NULL;
    if (c2) {
        printf("4.3 core context: CREATED, version %s\n", (const char *)glGetString(GL_VERSION));
    } else {
        printf("4.3 core context: FAILED (%s)\n", SDL_GetError());
    }
    return 0;
}
