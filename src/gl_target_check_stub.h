/* Minimal GL surface for tools/gl_targets_check.sh.
 *
 * WHY A STUB AND NOT A REAL HEADER: the check exists to compile the
 * AME_GL_DIRECT branch on a machine that may have no GLES headers at all, and
 * the property it must preserve is that the 4.3 COMPUTE ENUMS ARE ABSENT -
 * that absence is exactly what broke the emscripten build (round 1 of three).
 * The vendored glcorearb.h would supply those enums and defeat the check;
 * <GLES3/gl3.h> makes the check refuse to run wherever the header is missing.
 *
 * NOT A GENERAL GL HEADER. It declares exactly what src/render.c names, with
 * the prototypes GLES3 actually has, so a wrong call still fails here. If
 * render.c starts calling something new, this file gains a line - and the
 * check failing to compile is the correct signal that it is out of date.
 *
 * Deliberately does NOT define GL_SHADER_STORAGE_BUFFER, GL_COMPUTE_SHADER,
 * GL_ALL_BARRIER_BITS or GL_MAX_SHADER_STORAGE_BUFFER_BINDINGS.
 */
#ifndef AME_GL_TARGET_CHECK_STUB_H
#define AME_GL_TARGET_CHECK_STUB_H

#ifdef __cplusplus
extern "C" {
#endif

typedef unsigned int  GLenum;
typedef unsigned int  GLuint;
typedef int           GLint;
typedef int           GLsizei;
typedef long          GLsizeiptr;
typedef long          GLintptr;
typedef unsigned char GLboolean;
typedef unsigned char GLubyte;
typedef float         GLfloat;
typedef char          GLchar;
typedef unsigned int  GLbitfield;
typedef double        GLdouble;

/* --- the enums render.c names, minus the four compute ones on purpose --- */
#define GL_VERSION                   0x1F02
#define GL_RENDERER                  0x1F01
#define GL_VENDOR                    0x1F00
#define GL_SHADING_LANGUAGE_VERSION  0x8B8C
#define GL_MAJOR_VERSION             0x821B
#define GL_MINOR_VERSION             0x821C
#define GL_EXTENSIONS                0x1F03
#define GL_TRUE                      1
#define GL_FALSE                     0
#define GL_NO_ERROR                  0
#define GL_ZERO                      0
#define GL_ONE                       1
#define GL_NONE                      0
#define GL_INVALID_ENUM              0x0500
#define GL_INVALID_VALUE             0x0501
#define GL_INVALID_OPERATION         0x0502
#define GL_OUT_OF_MEMORY             0x0505
#define GL_TRIANGLES                 0x0004
#define GL_UNSIGNED_BYTE             0x1401
#define GL_RGB8                      0x8051
#define GL_SRGB8                     0x8C41
#define GL_SRGB8_ALPHA8              0x8C43
#define GL_UNSIGNED_SHORT            0x1403
#define GL_INT                       0x1404
#define GL_BYTE                      0x1400
#define GL_NEVER                     0x0200
#define GL_EQUAL                     0x0202
#define GL_NOTEQUAL                  0x0205
#define GL_GEQUAL                    0x0206
#define GL_UNSIGNED_INT              0x1405
#define GL_FLOAT                     0x1406
#define GL_DEPTH_COMPONENT           0x1902
#define GL_RGBA                      0x1908
#define GL_RGB                       0x1907
#define GL_RGBA8                     0x8058
#define GL_LINEAR                    0x2601
#define GL_NEAREST                   0x2600
#define GL_TEXTURE_2D                0x0DE1
#define GL_TEXTURE0                  0x84C0
#define GL_TEXTURE_MIN_FILTER        0x2801
#define GL_TEXTURE_MAG_FILTER        0x2800
#define GL_TEXTURE_WRAP_S            0x2802
#define GL_TEXTURE_WRAP_T            0x2803
#define GL_CLAMP_TO_EDGE             0x812F
#define GL_REPEAT                    0x2901
#define GL_UNPACK_ALIGNMENT          0x0CF5
#define GL_PACK_ALIGNMENT            0x0D05
#define GL_ARRAY_BUFFER              0x8892
#define GL_ELEMENT_ARRAY_BUFFER      0x8893
#define GL_STATIC_DRAW               0x88E4
#define GL_DYNAMIC_DRAW              0x88E8
#define GL_FRAMEBUFFER               0x8D40
#define GL_RENDERBUFFER              0x8D41
#define GL_COLOR_ATTACHMENT0         0x8CE0
#define GL_DEPTH_ATTACHMENT          0x8D00
#define GL_DEPTH_STENCIL_ATTACHMENT  0x821A
#define GL_FRAMEBUFFER_COMPLETE      0x8CD5
#define GL_DEPTH_COMPONENT24         0x81A6
#define GL_DEPTH_COMPONENT16         0x81A5
#define GL_DEPTH_STENCIL             0x84F9
#define GL_COLOR_BUFFER_BIT          0x4000
#define GL_DEPTH_BUFFER_BIT          0x0100
#define GL_DEPTH_TEST                0x0B71
#define GL_BLEND                     0x0BE2
#define GL_CULL_FACE                 0x0B44
#define GL_LEQUAL                    0x0203
#define GL_LESS                      0x0201
#define GL_ALWAYS                    0x0207
#define GL_SRC_ALPHA                 0x0302
#define GL_ONE_MINUS_SRC_ALPHA       0x0303
#define GL_BACK                      0x0405
#define GL_FRONT                     0x0404
#define GL_CCW                       0x0901
#define GL_VERTEX_SHADER             0x8B31
#define GL_FRAGMENT_SHADER           0x8B30
#define GL_COMPILE_STATUS            0x8B81
#define GL_LINK_STATUS               0x8B82
#define GL_INFO_LOG_LENGTH           0x8B84
#define GL_DEPTH_CLEAR_VALUE         0x0B73
#define GL_DEPTH_WRITEMASK           0x0B72
#define GL_BLEND_SRC_RGB             0x80C9
#define GL_BLEND_DST_RGB             0x80C8
#define GL_UNPACK_ROW_LENGTH         0x0CF2
#define GL_TEXTURE_BINDING_2D        0x8069
#define GL_MAX_TEXTURE_SIZE          0x0D33
#define GL_SCISSOR_TEST              0x0C11
#define GL_FRAMEBUFFER_BINDING       0x8CA6
#define GL_VIEWPORT                  0x0BA2
#define GL_ACTIVE_TEXTURE            0x84E0
#define GL_CURRENT_PROGRAM           0x8B8D
#define GL_ARRAY_BUFFER_BINDING      0x8894
#define GL_VERTEX_ARRAY_BINDING      0x85B5
#define GL_MAX_VERTEX_ATTRIBS        0x8869
#define GL_MAX_TEXTURE_IMAGE_UNITS   0x8872
#define GL_LOW_FLOAT                 0x8DF0
#define GL_MEDIUM_FLOAT              0x8DF1
#define GL_HIGH_FLOAT                0x8DF2
#define GL_LOW_INT                   0x8DF3
#define GL_MEDIUM_INT                0x8DF4
#define GL_HIGH_INT                  0x8DF5

#define GL_DEPTH_FUNC                 0x0B74
#define GL_RENDERBUFFER_BINDING       0x8CA7
#define GL_DRAW_FRAMEBUFFER           0x8CA9
#define GL_READ_FRAMEBUFFER           0x8CA8
#define GL_DST_COLOR                  0x0306
#define GL_GREATER                    0x0204
#define GL_RED                        0x1903
#define GL_R8                         0x8229
#define GL_TEXTURE1                   0x84C1

/* NOTE what is NOT here, and must never be: GL_SHADER_STORAGE_BUFFER,
 * GL_COMPUTE_SHADER, GL_ALL_BARRIER_BITS, GL_MAX_SHADER_STORAGE_BUFFER_BINDINGS,
 * GL_SHADER_STORAGE_BUFFER_BINDING, GL_MAX_COMPUTE_WORK_GROUP_COUNT,
 * GL_MAX_COMPUTE_WORK_GROUP_SIZE. Their absence in <GLES3/gl3.h> is the defect
 * this check exists to catch; supplying them here would make the check pass on
 * a tree that fails to build on web and android. GL_SILENCE_DEPRECATION is
 * Apple-only and equally absent. */


/* --- entry points, with GLES3 prototypes so a wrong call still fails --- */
void            glActiveTexture(GLenum texture);
void            glAttachShader(GLuint program, GLuint shader);
void            glBindAttribLocation(GLuint program, GLuint index, const GLchar *name);
void            glBindBuffer(GLenum target, GLuint buffer);
void            glBindFramebuffer(GLenum target, GLuint framebuffer);
void            glBindRenderbuffer(GLenum target, GLuint renderbuffer);
void            glBindTexture(GLenum target, GLuint texture);
void            glBindVertexArray(GLuint array);
void            glBlendFunc(GLenum sfactor, GLenum dfactor);
void            glFinish(void);
void            glBlitFramebuffer(GLint srcX0, GLint srcY0, GLint srcX1, GLint srcY1,
                                  GLint dstX0, GLint dstY0, GLint dstX1, GLint dstY1,
                                  GLbitfield mask, GLenum filter);
void            glBufferData(GLenum target, GLsizeiptr size, const void *data, GLenum usage);
void            glBufferSubData(GLenum target, GLintptr offset, GLsizeiptr size, const void *data);
GLenum          glCheckFramebufferStatus(GLenum target);
void            glClear(GLbitfield mask);
void            glClearColor(GLfloat red, GLfloat green, GLfloat blue, GLfloat alpha);
void            glClearDepthf(GLfloat depth);
void            glColorMask(GLboolean r, GLboolean g, GLboolean b, GLboolean a);
void            glCompileShader(GLuint shader);
GLuint          glCreateProgram(void);
GLuint          glCreateShader(GLenum type);
void            glCullFace(GLenum mode);
void            glDeleteBuffers(GLsizei n, const GLuint *buffers);
void            glDeleteFramebuffers(GLsizei n, const GLuint *framebuffers);
void            glDeleteProgram(GLuint program);
void            glDeleteRenderbuffers(GLsizei n, const GLuint *renderbuffers);
void            glDeleteShader(GLuint shader);
void            glDeleteTextures(GLsizei n, const GLuint *textures);
void            glDeleteVertexArrays(GLsizei n, const GLuint *arrays);
void            glDepthFunc(GLenum func);
void            glDepthMask(GLboolean flag);
void            glDisable(GLenum cap);
void            glDrawArrays(GLenum mode, GLint first, GLsizei count);
void            glDrawBuffers(GLsizei n, const GLenum *bufs);
void            glDrawElements(GLenum mode, GLsizei count, GLenum type, const void *indices);
void            glEnable(GLenum cap);
void            glEnableVertexAttribArray(GLuint index);
void            glFramebufferRenderbuffer(GLenum target, GLenum attachment,
                                          GLenum renderbuffertarget, GLuint renderbuffer);
void            glFramebufferTexture2D(GLenum target, GLenum attachment,
                                       GLenum textarget, GLuint texture, GLint level);
void            glGenBuffers(GLsizei n, GLuint *buffers);
void            glGenFramebuffers(GLsizei n, GLuint *framebuffers);
void            glGenRenderbuffers(GLsizei n, GLuint *renderbuffers);
void            glGenTextures(GLsizei n, GLuint *textures);
void            glGenVertexArrays(GLsizei n, GLuint *arrays);
GLenum          glGetError(void);
void            glGetFloatv(GLenum pname, GLfloat *data);
void            glGetBooleanv(GLenum pname, GLboolean *data);
void            glGetIntegerv(GLenum pname, GLint *data);
void            glGetProgramInfoLog(GLuint program, GLsizei bufSize, GLsizei *length, GLchar *infoLog);
void            glGetProgramiv(GLuint program, GLenum pname, GLint *params);
void            glGetShaderInfoLog(GLuint shader, GLsizei bufSize, GLsizei *length, GLchar *infoLog);
void            glGetShaderiv(GLuint shader, GLenum pname, GLint *params);
const GLubyte  *glGetString(GLenum name);
GLint           glGetUniformLocation(GLuint program, const GLchar *name);
void            glLinkProgram(GLuint program);
void            glPixelStorei(GLenum pname, GLint param);
void            glReadPixels(GLint x, GLint y, GLsizei width, GLsizei height,
                             GLenum format, GLenum type, void *pixels);
void            glRenderbufferStorage(GLenum target, GLenum internalformat,
                                      GLsizei width, GLsizei height);
void            glShaderSource(GLuint shader, GLsizei count,
                               const GLchar *const *string, const GLint *length);
void            glTexImage2D(GLenum target, GLint level, GLint internalformat,
                             GLsizei width, GLsizei height, GLint border,
                             GLenum format, GLenum type, const void *pixels);
void            glTexParameteri(GLenum target, GLenum pname, GLint param);
void            glTexParameteriv(GLenum target, GLenum pname, const GLint *params);
void            glTexSubImage2D(GLenum target, GLint level, GLint xoffset, GLint yoffset,
                                GLsizei width, GLsizei height, GLenum format,
                                GLenum type, const void *pixels);
void            glUniform1f(GLint location, GLfloat v0);
void            glUniform1i(GLint location, GLint v0);
void            glUniform2f(GLint location, GLfloat v0, GLfloat v1);
void            glUniform3fv(GLint location, GLsizei count, const GLfloat *value);
void            glUniformMatrix4fv(GLint location, GLsizei count, GLboolean transpose,
                                  const GLfloat *value);
void            glUseProgram(GLuint program);
void            glVertexAttribPointer(GLuint index, GLint size, GLenum type,
                                      GLboolean normalized, GLsizei stride,
                                      const void *pointer);
void            glViewport(GLint x, GLint y, GLsizei width, GLsizei height);

#ifdef __cplusplus
}
#endif

#endif /* AME_GL_TARGET_CHECK_STUB_H */
