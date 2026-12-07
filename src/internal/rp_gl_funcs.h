/* src/internal/rp_gl_funcs.h - the renderer's REQUIRED GL entry points.
 *
 * One list, two consumers: render.c declares and loads its table from it,
 * and tools/web_gl_check_main.c iterates the SAME names to prove a web
 * toolchain's proc table covers every one of them (#241 S3: on wasm32-wasi
 * the entry points come from SDL_GL_GetProcAddress - SDLop's generated
 * WebGL trampolines - and a name missing there is a renderer that cannot
 * start). Sharing the list is what keeps that check from ever drifting
 * against the table it checks.
 *
 * NAME is the Khronos UPPERCASE token, fn the exported glFunction name.
 * The loader path resolves "gl" #fn through an injected getter;
 * AME_GL_DIRECT targets bind the same names at link time. */
#ifndef rp_gl_funcs_h_
#define rp_gl_funcs_h_

#define AME_GL_FUNCS(X)                                                        \
    X(GETINTEGERV, GetIntegerv) \
    X(GENFRAMEBUFFERS, GenFramebuffers) X(BINDFRAMEBUFFER, BindFramebuffer) \
    X(FRAMEBUFFERTEXTURE2D, FramebufferTexture2D) X(CHECKFRAMEBUFFERSTATUS,  \
                                                    CheckFramebufferStatus) \
    X(GENRENDERBUFFERS, GenRenderbuffers) X(BINDRENDERBUFFER, BindRenderbuffer) \
    X(RENDERBUFFERSTORAGE, RenderbufferStorage)                              \
    X(FRAMEBUFFERRENDERBUFFER, FramebufferRenderbuffer) X(DRAWARRAYS,        \
                                                          DrawArrays)       \
    X(DELETEFRAMEBUFFERS, DeleteFramebuffers)                                \
    X(DELETERENDERBUFFERS, DeleteRenderbuffers) \
    X(UNIFORM3FV, Uniform3fv)       X(UNIFORM1F, Uniform1f)                     X(UNIFORM2F, Uniform2f) \
    X(CREATESHADER, CreateShader)   X(SHADERSOURCE, ShaderSource)              \
    X(COMPILESHADER, CompileShader) X(GETSHADERIV, GetShaderiv)                 \
    X(GETSHADERINFOLOG, GetShaderInfoLog) X(CREATEPROGRAM, CreateProgram)       \
    X(ATTACHSHADER, AttachShader)   X(LINKPROGRAM, LinkProgram)                 \
    X(GETPROGRAMIV, GetProgramiv)   X(GETPROGRAMINFOLOG, GetProgramInfoLog)     \
    X(DELETESHADER, DeleteShader)   \
    X(USEPROGRAM, UseProgram)       X(BINDATTRIBLOCATION, BindAttribLocation)   \
    X(GENBUFFERS, GenBuffers)       X(BINDBUFFER, BindBuffer)                   \
    X(BUFFERDATA, BufferData)       X(BUFFERSUBDATA, BufferSubData)             \
    X(GENVERTEXARRAYS, GenVertexArrays) X(BINDVERTEXARRAY, BindVertexArray)     \
    X(ENABLEVERTEXATTRIBARRAY, EnableVertexAttribArray)                         \
    X(VERTEXATTRIBPOINTER, VertexAttribPointer) X(DRAWELEMENTS, DrawElements)   \
    X(GETUNIFORMLOCATION, GetUniformLocation)                                  \
    X(UNIFORMMATRIX4FV, UniformMatrix4fv) X(UNIFORM1I, Uniform1i)               \
    X(GENTEXTURES, GenTextures)     X(BINDTEXTURE, BindTexture)                 \
    X(TEXIMAGE2D, TexImage2D)       X(TEXPARAMETERI, TexParameteri)             \
    X(TEXPARAMETERIV, TexParameteriv) X(TEXSUBIMAGE2D, TexSubImage2D)          \
    X(ACTIVETEXTURE, ActiveTexture) X(ENABLE, Enable) X(DISABLE, Disable)       \
    X(DEPTHFUNC, DepthFunc)         X(BLENDFUNC, BlendFunc)                     \
    X(DEPTHMASK, DepthMask)         X(CULLFACE, CullFace)                       \
    X(CLEARCOLOR, ClearColor)       X(CLEAR, Clear) X(VIEWPORT, Viewport)       \
    X(CLEARDEPTHF, ClearDepthf) /* GLES3 has NO glClearDepth (double):\
                                    * WebGL2 and the Android NDK reject it,\
                                    * which is how this got caught */          \
    X(READPIXELS, ReadPixels)       X(GETERROR, GetError) X(FINISH, Finish)     \
    X(GETBOOLEANV, GetBooleanv)     X(GETFLOATV, GetFloatv)                     \
    X(GETSTRING, GetString)         X(DELETETEXTURES, DeleteTextures)           \
    X(DELETEBUFFERS, DeleteBuffers) X(DELETEVERTEXARRAYS, DeleteVertexArrays)   \
    X(DELETEPROGRAM, DeleteProgram) X(PIXELSTOREI, PixelStorei)           \
    X(COLORMASK, ColorMask)       X(DRAWBUFFERS, DrawBuffers)                 \
    /* glBlitFramebuffer: GL 3.0 core AND GLES3 core, so it is on every target
     * this engine supports - which is exactly why presenting a frame from an
     * app target can be a blit rather than a second render pass. */          \
    X(BLITFRAMEBUFFER, BlitFramebuffer)
/* NOTE: no glDrawBuffer (singular): desktop-only, absent from GLES3/WebGL2.
 * The one depth-only FBO site uses glDrawBuffers(1, {GL_NONE}), which is
 * valid on desktop GL 3.0+ too — one call for every target. */

#endif /* rp_gl_funcs_h_ */
