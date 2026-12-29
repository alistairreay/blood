// The OpenGL ES 2.0 renderer for ui on Linux (pkg/ui/linux/gles2_linux.c), behind ui_gles2_backend():
// the frame wgpu_linux.c draws, in the same banded layer order (base then overlay; within each
// ascending draw band: quads, tris, images, strokes, icon glyphs, caller glyphs), for GPUs without
// Vulkan. It is written for the PowerVR SGX543MP4 (Mesa apple-sgx) and runs on any GLES2 driver, into a
// Wayland or X11 window or a headless framebuffer it can write out as a PNG.
//
// EGL, GLESv2 and wayland-egl are opened with dlopen, so this file needs none of their headers and
// adds no library to the link. GLES2 has no instancing and no storage buffers: every instance becomes
// four vertices here, drawn through one static index buffer, and state changes split the batches.
//
// Two things differ from the wgpu renderer. The framebuffer holds sRGB bytes and blends them as they
// are, so colours are encoded before they are written. And rectangular clips are applied to the
// geometry on whole pixels, which lets text runs with different clips share a draw call; only a
// clip that rounds, fades or cuts a triangle reaches the shaders and the scissor.
#define _POSIX_C_SOURCE 200809L
#include "ui_linux.h"

#if !UI_LINUX_HAS_GLES2

const UiGpuBackend *ui_gles2_backend(void) { return NULL; }

#else

#include <dlfcn.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "../ui_clips.h"

// ---- EGL and GLES2, declared here from the Khronos registry ----

typedef void        *EGLDisplay;
typedef void        *EGLConfig;
typedef void        *EGLContext;
typedef void        *EGLSurface;
typedef uintptr_t    EGLNativeWindowType;
typedef int32_t      EGLint;
typedef unsigned int EGLenum;
typedef unsigned int EGLBoolean;

typedef unsigned int  GLenum;
typedef unsigned int  GLuint;
typedef unsigned int  GLbitfield;
typedef int           GLint;
typedef int           GLsizei;
typedef unsigned char GLboolean;
typedef unsigned char GLubyte;
typedef float         GLfloat;
typedef char          GLchar;
typedef intptr_t      GLsizeiptr;

#define EGL_NO_DISPLAY              ((EGLDisplay)0)
#define EGL_NO_CONTEXT              ((EGLContext)0)
#define EGL_NO_SURFACE              ((EGLSurface)0)
#define EGL_DEFAULT_DISPLAY         ((void *)0)
#define EGL_BAD_NATIVE_WINDOW       0x300B
#define EGL_BAD_SURFACE             0x300D
#define EGL_CONTEXT_LOST            0x300E
#define EGL_ALPHA_SIZE              0x3021
#define EGL_BLUE_SIZE               0x3022
#define EGL_GREEN_SIZE              0x3023
#define EGL_RED_SIZE                0x3024
#define EGL_DEPTH_SIZE              0x3025
#define EGL_STENCIL_SIZE            0x3026
#define EGL_SAMPLES                 0x3031
#define EGL_SURFACE_TYPE            0x3033
#define EGL_NONE                    0x3038
#define EGL_RENDERABLE_TYPE         0x3040
#define EGL_EXTENSIONS              0x3055
#define EGL_HEIGHT                  0x3056
#define EGL_WIDTH                   0x3057
#define EGL_DRAW                    0x3059
#define EGL_READ                    0x305A
#define EGL_CONTEXT_CLIENT_VERSION  0x3098
#define EGL_OPENGL_ES_API           0x30A0
#define EGL_PBUFFER_BIT             0x0001
#define EGL_WINDOW_BIT              0x0004
#define EGL_OPENGL_ES2_BIT          0x0004
#define EGL_PLATFORM_X11_KHR        0x31D5
#define EGL_PLATFORM_WAYLAND_KHR    0x31D8
#define EGL_PLATFORM_SURFACELESS_MESA 0x31DD

#define GL_FALSE                    0
#define GL_TRUE                     1
#define GL_ZERO                     0
#define GL_ONE                      1
#define GL_ONE_MINUS_SRC_ALPHA      0x0303
#define GL_TRIANGLES                0x0004
#define GL_NO_ERROR                 0
#define GL_CULL_FACE                0x0B44
#define GL_DEPTH_TEST               0x0B71
#define GL_STENCIL_TEST             0x0B90
#define GL_DITHER                   0x0BD0
#define GL_BLEND                    0x0BE2
#define GL_SCISSOR_TEST             0x0C11
#define GL_UNPACK_ALIGNMENT         0x0CF5
#define GL_PACK_ALIGNMENT           0x0D05
#define GL_MAX_TEXTURE_SIZE         0x0D33
#define GL_MAX_VIEWPORT_DIMS        0x0D3A
#define GL_TEXTURE_2D               0x0DE1
#define GL_UNSIGNED_BYTE            0x1401
#define GL_UNSIGNED_SHORT           0x1403
#define GL_FLOAT                    0x1406
#define GL_RED_EXT                  0x1903
#define GL_ALPHA                    0x1906
#define GL_RGBA                     0x1908
#define GL_EXTENSIONS               0x1F03
#define GL_NEAREST                  0x2600
#define GL_LINEAR                   0x2601
#define GL_TEXTURE_MAG_FILTER       0x2800
#define GL_TEXTURE_MIN_FILTER       0x2801
#define GL_TEXTURE_WRAP_S           0x2802
#define GL_TEXTURE_WRAP_T           0x2803
#define GL_COLOR_BUFFER_BIT         0x4000u
#define GL_FUNC_ADD                 0x8006
#define GL_CLAMP_TO_EDGE            0x812F
#define GL_TEXTURE0                 0x84C0
#define GL_MAX_VERTEX_ATTRIBS       0x8869
#define GL_ARRAY_BUFFER             0x8892
#define GL_ELEMENT_ARRAY_BUFFER     0x8893
#define GL_STREAM_DRAW              0x88E0
#define GL_STATIC_DRAW              0x88E4
#define GL_FRAGMENT_SHADER          0x8B30
#define GL_VERTEX_SHADER            0x8B31
#define GL_COMPILE_STATUS           0x8B81
#define GL_LINK_STATUS              0x8B82
#define GL_FRAMEBUFFER_COMPLETE     0x8CD5
#define GL_COLOR_ATTACHMENT0        0x8CE0
#define GL_FRAMEBUFFER              0x8D40

#define EGL_FNS(X)                                                                                  \
    X(EGLDisplay, eglGetDisplay, (void *))                                                          \
    X(EGLBoolean, eglInitialize, (EGLDisplay, EGLint *, EGLint *))                                  \
    X(EGLBoolean, eglBindAPI, (EGLenum))                                                            \
    X(EGLBoolean, eglChooseConfig, (EGLDisplay, const EGLint *, EGLConfig *, EGLint, EGLint *))     \
    X(EGLBoolean, eglGetConfigAttrib, (EGLDisplay, EGLConfig, EGLint, EGLint *))                    \
    X(EGLContext, eglCreateContext, (EGLDisplay, EGLConfig, EGLContext, const EGLint *))            \
    X(EGLBoolean, eglDestroyContext, (EGLDisplay, EGLContext))                                      \
    X(EGLSurface, eglCreateWindowSurface, (EGLDisplay, EGLConfig, EGLNativeWindowType, const EGLint *)) \
    X(EGLSurface, eglCreatePbufferSurface, (EGLDisplay, EGLConfig, const EGLint *))                 \
    X(EGLBoolean, eglDestroySurface, (EGLDisplay, EGLSurface))                                      \
    X(EGLBoolean, eglQuerySurface, (EGLDisplay, EGLSurface, EGLint, EGLint *))                      \
    X(EGLContext, eglGetCurrentContext, (void))                                                     \
    X(EGLSurface, eglGetCurrentSurface, (EGLint))                                                   \
    X(EGLBoolean, eglMakeCurrent, (EGLDisplay, EGLSurface, EGLSurface, EGLContext))                 \
    X(EGLBoolean, eglSwapBuffers, (EGLDisplay, EGLSurface))                                         \
    X(EGLBoolean, eglSwapInterval, (EGLDisplay, EGLint))                                            \
    X(EGLint, eglGetError, (void))                                                                  \
    X(const char *, eglQueryString, (EGLDisplay, EGLint))                                           \
    X(void *, eglGetProcAddress, (const char *))

#define GL_FNS(X)                                                                                   \
    X(GLenum, glGetError, (void))                                                                   \
    X(const GLubyte *, glGetString, (GLenum))                                                       \
    X(void, glGetIntegerv, (GLenum, GLint *))                                                       \
    X(void, glViewport, (GLint, GLint, GLsizei, GLsizei))                                           \
    X(void, glScissor, (GLint, GLint, GLsizei, GLsizei))                                            \
    X(void, glEnable, (GLenum))                                                                     \
    X(void, glDisable, (GLenum))                                                                    \
    X(void, glClearColor, (GLfloat, GLfloat, GLfloat, GLfloat))                                     \
    X(void, glClear, (GLbitfield))                                                                  \
    X(void, glBlendFunc, (GLenum, GLenum))                                                          \
    X(void, glBlendEquation, (GLenum))                                                              \
    X(void, glColorMask, (GLboolean, GLboolean, GLboolean, GLboolean))                              \
    X(void, glFlush, (void))                                                                        \
    X(void, glFinish, (void))                                                                       \
    X(void, glPixelStorei, (GLenum, GLint))                                                         \
    X(void, glReadPixels, (GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, void *))                 \
    X(GLuint, glCreateShader, (GLenum))                                                             \
    X(void, glShaderSource, (GLuint, GLsizei, const GLchar *const *, const GLint *))                \
    X(void, glCompileShader, (GLuint))                                                              \
    X(void, glGetShaderiv, (GLuint, GLenum, GLint *))                                               \
    X(void, glGetShaderInfoLog, (GLuint, GLsizei, GLsizei *, GLchar *))                             \
    X(void, glDeleteShader, (GLuint))                                                               \
    X(GLuint, glCreateProgram, (void))                                                              \
    X(void, glAttachShader, (GLuint, GLuint))                                                       \
    X(void, glBindAttribLocation, (GLuint, GLuint, const GLchar *))                                 \
    X(void, glLinkProgram, (GLuint))                                                                \
    X(void, glGetProgramiv, (GLuint, GLenum, GLint *))                                              \
    X(void, glGetProgramInfoLog, (GLuint, GLsizei, GLsizei *, GLchar *))                            \
    X(void, glDeleteProgram, (GLuint))                                                              \
    X(void, glUseProgram, (GLuint))                                                                 \
    X(GLint, glGetUniformLocation, (GLuint, const GLchar *))                                        \
    X(void, glUniform1i, (GLint, GLint))                                                            \
    X(void, glUniform1f, (GLint, GLfloat))                                                          \
    X(void, glUniform2f, (GLint, GLfloat, GLfloat))                                                 \
    X(void, glUniform4f, (GLint, GLfloat, GLfloat, GLfloat, GLfloat))                               \
    X(void, glGenBuffers, (GLsizei, GLuint *))                                                      \
    X(void, glDeleteBuffers, (GLsizei, const GLuint *))                                             \
    X(void, glBindBuffer, (GLenum, GLuint))                                                         \
    X(void, glBufferData, (GLenum, GLsizeiptr, const void *, GLenum))                               \
    X(void, glEnableVertexAttribArray, (GLuint))                                                    \
    X(void, glDisableVertexAttribArray, (GLuint))                                                   \
    X(void, glVertexAttribPointer, (GLuint, GLint, GLenum, GLboolean, GLsizei, const void *))       \
    X(void, glDrawElements, (GLenum, GLsizei, GLenum, const void *))                                \
    X(void, glDrawArrays, (GLenum, GLint, GLsizei))                                                 \
    X(void, glActiveTexture, (GLenum))                                                              \
    X(void, glGenTextures, (GLsizei, GLuint *))                                                     \
    X(void, glDeleteTextures, (GLsizei, const GLuint *))                                            \
    X(void, glBindTexture, (GLenum, GLuint))                                                        \
    X(void, glTexParameteri, (GLenum, GLenum, GLint))                                               \
    X(void, glTexImage2D, (GLenum, GLint, GLint, GLsizei, GLsizei, GLint, GLenum, GLenum, const void *)) \
    X(void, glTexSubImage2D, (GLenum, GLint, GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, const void *)) \
    X(void, glGenFramebuffers, (GLsizei, GLuint *))                                                 \
    X(void, glDeleteFramebuffers, (GLsizei, const GLuint *))                                        \
    X(void, glBindFramebuffer, (GLenum, GLuint))                                                    \
    X(void, glFramebufferTexture2D, (GLenum, GLenum, GLenum, GLuint, GLint))                        \
    X(GLenum, glCheckFramebufferStatus, (GLenum))

#define FN_FIELD(ret, name, args) ret (*name) args;

typedef struct {
    EGL_FNS(FN_FIELD)
    // Extensions: NULL when the driver has none.
    EGLDisplay (*eglGetPlatformDisplayEXT)(EGLenum, void *, const EGLint *);
    EGLBoolean (*eglSwapBuffersWithDamageKHR)(EGLDisplay, EGLSurface, const EGLint *, EGLint);
} EglLib;

typedef struct {
    GL_FNS(FN_FIELD)
    void (*glDiscardFramebufferEXT)(GLenum, GLsizei, const GLenum *);
} GlLib;

// struct wl_egl_window, which wayland-egl keeps opaque.
typedef struct WlEglWindow WlEglWindow;
typedef struct {
    WlEglWindow *(*wl_egl_window_create)(void *surface, int w, int h);
    void         (*wl_egl_window_destroy)(WlEglWindow *win);
    void         (*wl_egl_window_resize)(WlEglWindow *win, int w, int h, int dx, int dy);
} WlEglLib;

// Shared by every window and, once loaded, never closed: a live context calls through them.
static pthread_mutex_t g_libs_mu = PTHREAD_MUTEX_INITIALIZER;
static bool            g_gl_loaded, g_wl_loaded;
static EglLib          g_egl;
static GlLib           g_gl;
static WlEglLib        g_wl;

static void *gles2_open_lib(const char *name, const char *fallback) {
    void *lib = dlopen(name, RTLD_NOW | RTLD_LOCAL);
    return lib ? lib : dlopen(fallback, RTLD_NOW | RTLD_LOCAL);
}

// Stores p in the function pointer at fn. Some drivers answer small integers for names they lack.
static bool gles2_store_fn(void *fn, void *p) {
    if ((uintptr_t)p < 0x1000u) return false;
    memcpy(fn, &p, sizeof(p));
    return true;
}

static bool gles2_load_libs_locked(void) {
    if (g_gl_loaded) return true;
    void *egl_lib = gles2_open_lib("libEGL.so.1", "libEGL.so");
    void *gl_lib = gles2_open_lib("libGLESv2.so.2", "libGLESv2.so");
    const char *missing = !egl_lib ? "libEGL.so.1" : !gl_lib ? "libGLESv2.so.2" : NULL;
    EglLib egl = { 0 };
    GlLib gl = { 0 };
#define LOAD_EGL(ret, name, args) \
    if (!missing && !gles2_store_fn(&egl.name, dlsym(egl_lib, #name))) missing = #name;
#define LOAD_GL(ret, name, args) \
    if (!missing && !gles2_store_fn(&gl.name, dlsym(gl_lib, #name)) && \
        !gles2_store_fn(&gl.name, egl.eglGetProcAddress(#name))) missing = #name;
    EGL_FNS(LOAD_EGL)
    GL_FNS(LOAD_GL)
#undef LOAD_EGL
#undef LOAD_GL
    if (missing) {
        fprintf(stderr, "ui gles2: %s is not available\n", missing);
        if (gl_lib) dlclose(gl_lib);
        if (egl_lib) dlclose(egl_lib);
        return false;
    }
    // Each stays NULL when the driver has no such entry point. Whether the display or the context
    // really supports it is checked by extension name where it is used.
    if (!gles2_store_fn(&egl.eglGetPlatformDisplayEXT, egl.eglGetProcAddress("eglGetPlatformDisplayEXT")))
        (void)gles2_store_fn(&egl.eglGetPlatformDisplayEXT, egl.eglGetProcAddress("eglGetPlatformDisplay"));
    if (!gles2_store_fn(&egl.eglSwapBuffersWithDamageKHR, egl.eglGetProcAddress("eglSwapBuffersWithDamageKHR")))
        (void)gles2_store_fn(&egl.eglSwapBuffersWithDamageKHR, egl.eglGetProcAddress("eglSwapBuffersWithDamageEXT"));
    (void)gles2_store_fn(&gl.glDiscardFramebufferEXT, egl.eglGetProcAddress("glDiscardFramebufferEXT"));
    g_egl = egl;
    g_gl = gl;
    g_gl_loaded = true;
    return true;
}

static bool gles2_load_libs(void) {
    pthread_mutex_lock(&g_libs_mu);
    bool ok = gles2_load_libs_locked();
    pthread_mutex_unlock(&g_libs_mu);
    return ok;
}

// Only a Wayland window needs wayland-egl, so headless and X11 hosts run without it.
static bool gles2_load_wayland(void) {
    pthread_mutex_lock(&g_libs_mu);
    if (!g_wl_loaded) {
        void *lib = gles2_open_lib("libwayland-egl.so.1", "libwayland-egl.so");
        g_wl_loaded = lib
            && gles2_store_fn(&g_wl.wl_egl_window_create, dlsym(lib, "wl_egl_window_create"))
            && gles2_store_fn(&g_wl.wl_egl_window_destroy, dlsym(lib, "wl_egl_window_destroy"))
            && gles2_store_fn(&g_wl.wl_egl_window_resize, dlsym(lib, "wl_egl_window_resize"));
        if (!g_wl_loaded) {
            fprintf(stderr, "ui gles2: libwayland-egl.so.1 is not available\n");
            if (lib) dlclose(lib);
        }
    }
    bool ok = g_wl_loaded;
    pthread_mutex_unlock(&g_libs_mu);
    return ok;
}

// Whether a space-separated extension list names exactly `name`.
static bool gles2_has_ext(const char *list, const char *name) {
    size_t n = strlen(name);
    for (const char *p = list; p && (p = strstr(p, name)) != NULL; p += n) {
        if ((p == list || p[-1] == ' ') && (p[n] == ' ' || p[n] == '\0')) return true;
    }
    return false;
}

// ---- Shaders ----
//
// GLSL ES 1.00 within the SGX543's limits: 8 attributes, all bound by location before linking; at most 7
// varying vectors and 28 varying floats a program; at most 48 live fragment temporaries of the 64 the
// compiler has; constant loop bounds; a positive base for every pow. A program that samples a texture
// has no branch that differs between pixels, only `if`s on uniforms: the driver rejects the others.
//
// Positions are Blood's logical points, y down. Fragments take their own point from gl_FragCoord, as
// frag_pt in shaders.wgsl.inc does, so every primitive that shares a pixel evaluates the same point.

#define SHADER_HEAD "#version 100\nprecision highp float;\n"

#define VS_HEAD SHADER_HEAD \
    "uniform vec2 u_viewport;\n" \
    "attribute vec2 a_pos;\n" \
    "vec4 to_ndc(vec2 pt) {\n" \
    "    return vec4((pt.x / u_viewport.x) * 2.0 - 1.0, 1.0 - (pt.y / u_viewport.y) * 2.0, 0.0, 1.0);\n" \
    "}\n"

// clip_cov is clip_coverage in shaders.wgsl.inc without its branches: all four corners are evaluated,
// and `on` drops those whose square the point is outside of. u_clip_mode is 0 for no clip, 1 for a
// rectangle and 2 for a rounded one. Geometry and scissor already end on the clip's pixels, so the
// rectangle test allows a thousandth of a point for rounding.
#define FS_HEAD SHADER_HEAD \
    "uniform vec2 u_target_px;\n" \
    "uniform vec2 u_inv_px_to_pt;\n" \
    "uniform float u_cov_k;\n" \
    "uniform vec4 u_clip_rect;\n" \
    "uniform vec4 u_clip_radii;\n" \
    "uniform float u_clip_mode;\n" \
    "vec2 frag_pt() {\n" \
    "    return vec2(gl_FragCoord.x * u_inv_px_to_pt.x, (u_target_px.y - gl_FragCoord.y) * u_inv_px_to_pt.y);\n" \
    "}\n" \
    "float clip_cov(vec2 pt) {\n" \
    "    float cov = 1.0;\n" \
    "    if (u_clip_mode > 0.5) {\n" \
    "        vec2 lo = pt - u_clip_rect.xy;\n" \
    "        vec2 hi = u_clip_rect.zw - pt;\n" \
    "        float e = min(min(lo.x, lo.y), min(hi.x, hi.y));\n" \
    "        cov = step(-0.001, e);\n" \
    "        if (u_clip_mode > 1.5) {\n" \
    "            vec4 vx = u_clip_radii - vec4(lo.x, hi.x, hi.x, lo.x);\n" \
    "            vec4 vy = u_clip_radii - vec4(lo.y, lo.y, hi.y, hi.y);\n" \
    "            vec4 on = step(0.00001, vx) * step(0.00001, vy);\n" \
    "            vec4 dc = (sqrt(max(vx * vx + vy * vy, vec4(1e-9))) - u_clip_radii) * on - 1000.0 * (vec4(1.0) - on);\n" \
    "            float d = max(-e, max(max(dc.x, dc.y), max(dc.z, dc.w)));\n" \
    "            cov *= clamp(0.5 - d * u_cov_k, 0.0, 1.0);\n" \
    "        }\n" \
    "    }\n" \
    "    return cov;\n" \
    "}\n"

// sdf_rrect in shaders.wgsl.inc. `corner` is 0 for circular corners, 1 for continuous ones (a p = 2.7
// superellipse easing to a circle as the radius nears the half height) and 2 for a sharp rect, whose
// geometry is exactly its pixels.
#define FS_RRECT \
    "float corner_radius(vec2 p, vec4 r) {\n" \
    "    vec2 side = mix(r.xw, r.yz, step(0.000001, p.x));\n" \
    "    return mix(side.x, side.y, step(0.000001, p.y));\n" \
    "}\n" \
    "float sdf_rrect(vec2 p, vec2 hs, float r, float corner) {\n" \
    "    float mh = min(hs.x, hs.y);\n" \
    "    float rad = min(r, mh);\n" \
    "    vec2 q = abs(p) - hs + vec2(rad);\n" \
    "    vec2 qp = max(q, vec2(0.0));\n" \
    "    float outer = length(qp);\n" \
    "    if (corner > 0.5 && rad > 1.5 && rad < mh * 0.95 && qp.x > 0.0 && qp.y > 0.0) {\n" \
    "        float e = mix(2.7, 2.0, smoothstep(0.55, 0.95, rad / max(mh, 0.0001)));\n" \
    "        vec2 n = pow(max(qp / rad, vec2(1e-6)), vec2(e));\n" \
    "        outer = pow(max(n.x + n.y, 1e-6), 1.0 / e) * rad;\n" \
    "    }\n" \
    "    return outer + min(max(q.x, q.y), 0.0) - rad;\n" \
    "}\n" \
    "float fill_coverage(float d, float corner) {\n" \
    "    return corner > 1.5 ? 1.0 : clamp(0.5 - d * u_cov_k, 0.0, 1.0);\n" \
    "}\n" \
    "float ring_coverage(float fill, float d, float width) {\n" \
    "    return clamp(fill - clamp(0.5 - (d + width) * u_cov_k, 0.0, 1.0), 0.0, 1.0);\n" \
    "}\n"

// Encodes a linear premultiplied colour to premultiplied sRGB, with Jimenez's interleaved gradient
// noise of half a step either way so an 8-bit ramp does not band. A lit rim can pass alpha 1, which
// blending would clamp: it is clamped first, so the colour is not taken for a darker one.
#define FS_ENCODE \
    "float ign_dither() {\n" \
    "    return (fract(52.9829189 * fract(dot(gl_FragCoord.xy, vec2(0.06711056, 0.00583715)))) - 0.5) / 255.0;\n" \
    "}\n" \
    "vec3 lin_to_srgb_v3(vec3 l) {\n" \
    "    vec3 c = max(l, vec3(0.0));\n" \
    "    vec3 hi = 1.055 * pow(max(c, vec3(0.0031308)), vec3(0.41666667)) - vec3(0.055);\n" \
    "    return mix(hi, c * 12.92, step(c, vec3(0.0031308)));\n" \
    "}\n" \
    "vec4 encode(vec4 c) {\n" \
    "    float a = min(c.a, 1.0);\n" \
    "    vec3 s = lin_to_srgb_v3(c.rgb / max(a, 1e-6)) + vec3(ign_dither());\n" \
    "    return vec4(max(s, vec3(0.0)) * a, a);\n" \
    "}\n"

// What every stroke does with its distance d and arc-length position s: v_fx is the feathered tail's
// slope and start, then the dashes per unit of s. `duty` is how much of each dash is drawn.
#define FS_STROKE \
    "uniform float u_stroke_k;\n" \
    "varying vec4 v_fx;\n" \
    "varying vec4 v_color;\n" \
    "vec4 stroke_ink(float hw, float d, float s, float duty, float keep, vec2 pt) {\n" \
    "    float cov = clamp((hw - d) * u_stroke_k + 0.5, 0.0, 1.0) * keep;\n" \
    "    float fade = clamp((s - v_fx.y) * v_fx.x, 0.0, 1.0);\n" \
    "    float dash = step(fract(s * v_fx.z), duty);\n" \
    "    return v_color * (cov * fade * fade * dash * clip_cov(pt));\n" \
    "}\n"

// PROG_SOLID_RECT: a sharp rect of one colour, its geometry snapped to the pixels it covers.
// 2 attributes; 1 varying vector (4 floats).
static const char k_solid_vs[] = VS_HEAD
    "attribute vec4 a_color;\n"
    "varying vec4 v_color;\n"
    "void main() {\n"
    "    gl_Position = to_ndc(a_pos);\n"
    "    v_color = a_color;\n"
    "}\n";
static const char k_solid_fs[] = SHADER_HEAD
    "varying vec4 v_color;\n"
    "void main() {\n"
    "    gl_FragColor = v_color;\n"
    "}\n";

// PROG_RRECT: a rounded rect and its border, partitioned so their shared edge is counted once. With
// opaque black and a (GL_ZERO, GL_ONE_MINUS_SRC_ALPHA) blend it is the vibrancy hole punch.
// a_rect is centre and half size, a_style border width and corner kind.
// 6 attributes; 5 varying vectors (18 floats).
static const char k_rrect_vs[] = VS_HEAD
    "attribute vec4 a_rect;\n"
    "attribute vec4 a_radii;\n"
    "attribute vec2 a_style;\n"
    "attribute vec4 a_fill;\n"
    "attribute vec4 a_ink;\n"
    "varying vec4 v_rect;\n"
    "varying vec4 v_radii;\n"
    "varying vec2 v_style;\n"
    "varying vec4 v_fill;\n"
    "varying vec4 v_ink;\n"
    "void main() {\n"
    "    gl_Position = to_ndc(a_pos);\n"
    "    v_rect = a_rect;\n"
    "    v_radii = a_radii;\n"
    "    v_style = a_style;\n"
    "    v_fill = a_fill;\n"
    "    v_ink = a_ink;\n"
    "}\n";
static const char k_rrect_fs[] = FS_HEAD FS_RRECT
    "varying vec4 v_rect;\n"
    "varying vec4 v_radii;\n"
    "varying vec2 v_style;\n"
    "varying vec4 v_fill;\n"
    "varying vec4 v_ink;\n"
    "void main() {\n"
    "    vec2 pt = frag_pt();\n"
    "    vec2 p = pt - v_rect.xy;\n"
    "    float d = sdf_rrect(p, v_rect.zw, corner_radius(p, v_radii), v_style.y);\n"
    "    float fill = fill_coverage(d, v_style.y);\n"
    "    vec4 edge = v_ink * ring_coverage(fill, d, v_style.x);\n"
    "    gl_FragColor = (edge + v_fill * max(fill - edge.a, 0.0)) * clip_cov(pt);\n"
    "}\n";

// PROG_SHADOW: the Gaussian shadow outside a rect, drawn just before the rect itself: Wallace's
// analytical box blur over the Abramowitz & Stegun 7.1.26 erf, with a tangential correction at round
// corners. a_shadow is blur, vertical offset, alpha and corner kind. u_shadow_exp turns the alpha that
// darkens linear light into the one that darkens sRGB bytes as much.
// 4 attributes; 3 varying vectors (12 floats).
static const char k_shadow_vs[] = VS_HEAD
    "attribute vec4 a_rect;\n"
    "attribute vec4 a_radii;\n"
    "attribute vec4 a_shadow;\n"
    "varying vec4 v_rect;\n"
    "varying vec4 v_radii;\n"
    "varying vec4 v_shadow;\n"
    "void main() {\n"
    "    gl_Position = to_ndc(a_pos);\n"
    "    v_rect = a_rect;\n"
    "    v_radii = a_radii;\n"
    "    v_shadow = a_shadow;\n"
    "}\n";
static const char k_shadow_fs[] = FS_HEAD FS_RRECT
    "uniform float u_shadow_exp;\n"
    "varying vec4 v_rect;\n"
    "varying vec4 v_radii;\n"
    "varying vec4 v_shadow;\n"
    "vec2 poly_erf(vec2 x) {\n"
    "    vec2 a = abs(x);\n"
    "    vec2 t = 1.0 / (1.0 + 0.3275911 * a);\n"
    "    vec2 y = ((((1.061405429 * t - 1.453152027) * t + 1.421413741) * t - 0.284496736) * t + 0.254829592) * t;\n"
    "    return sign(x) * (1.0 - y * exp(-a * a));\n"
    "}\n"
    "void main() {\n"
    "    vec2 pt = frag_pt();\n"
    "    vec2 hs = v_rect.zw;\n"
    "    vec2 p = pt - v_rect.xy;\n"
    "    float outside = 1.0;\n"
    "    if (v_shadow.w < 1.5) {\n"
    "        float body = sdf_rrect(p, hs, corner_radius(p, v_radii), v_shadow.w);\n"
    "        outside = 1.0 - clamp(0.5 - body * u_cov_k, 0.0, 1.0);\n"
    "    }\n"
    "    p.y -= v_shadow.y;\n"
    "    float s = max(v_shadow.x * 0.5, 0.5);\n"
    "    float inv_s = 0.70710678 / s;\n"
    "    vec2 q = abs(p);\n"
    "    float shade;\n"
    "    if (v_shadow.w > 1.5) {\n"
    "        vec2 g = 0.5 * (poly_erf((hs - q) * inv_s) + poly_erf((hs + q) * inv_s));\n"
    "        shade = g.x * g.y;\n"
    "    } else {\n"
    "        float tx = smoothstep(-s, s, p.x);\n"
    "        float r = mix(mix(v_radii.x, v_radii.y, tx), mix(v_radii.w, v_radii.z, tx), smoothstep(-s, s, p.y));\n"
    "        r = min(r, min(hs.x, hs.y));\n"
    "        q += vec2(r) - hs;\n"
    "        float d = length(max(q, vec2(0.0))) + min(max(q.x, q.y), 0.0) - r;\n"
    "        float delta = 1.5 * s * s / max(r, 0.001);\n"
    "        vec2 g = 0.5 - 0.5 * poly_erf(vec2(d, d + delta) * inv_s);\n"
    "        float corner = 0.0;\n"
    "        if (q.x > 0.0 && q.y > 0.0) {\n"
    "            corner = 1.0;\n"
    "        } else if (q.y > 0.0) {\n"
    "            corner = clamp(0.5 + q.x * (0.5 / s), 0.0, 1.0);\n"
    "        } else if (q.x > 0.0) {\n"
    "            corner = clamp(0.5 + q.y * (0.5 / s), 0.0, 1.0);\n"
    "        }\n"
    "        shade = g.x + (g.y - g.x) * 0.3333333 * corner;\n"
    "    }\n"
    "    shade = 1.0 - pow(max(1.0 - clamp(shade, 0.0, 1.0) * v_shadow.z, 1e-6), u_shadow_exp);\n"
    "    float a = shade * outside * clip_cov(pt);\n"
    "    float noise = (fract(52.9829189 * fract(dot(gl_FragCoord.xy, vec2(0.06711056, 0.00583715)))) - 0.5) / 255.0;\n"
    "    gl_FragColor = vec4(0.0, 0.0, 0.0, max(a + noise, 0.0) * step(0.0005, a));\n"
    "}\n";

// PROG_GRADIENT: a rounded two-stop gradient, mixed in linear light, with an optional white inner rim.
// a_style is 1 for vertical, rim width, rim alpha and corner kind.
// 6 attributes; 5 varying vectors (20 floats).
static const char k_gradient_vs[] = VS_HEAD
    "attribute vec4 a_rect;\n"
    "attribute vec4 a_radii;\n"
    "attribute vec4 a_from;\n"
    "attribute vec4 a_to;\n"
    "attribute vec4 a_style;\n"
    "varying vec4 v_rect;\n"
    "varying vec4 v_radii;\n"
    "varying vec4 v_from;\n"
    "varying vec4 v_to;\n"
    "varying vec4 v_style;\n"
    "void main() {\n"
    "    gl_Position = to_ndc(a_pos);\n"
    "    v_rect = a_rect;\n"
    "    v_radii = a_radii;\n"
    "    v_from = a_from;\n"
    "    v_to = a_to;\n"
    "    v_style = a_style;\n"
    "}\n";
static const char k_gradient_fs[] = FS_HEAD FS_RRECT FS_ENCODE
    "varying vec4 v_rect;\n"
    "varying vec4 v_radii;\n"
    "varying vec4 v_from;\n"
    "varying vec4 v_to;\n"
    "varying vec4 v_style;\n"
    "void main() {\n"
    "    vec2 pt = frag_pt();\n"
    "    vec2 p = pt - v_rect.xy;\n"
    "    float d = sdf_rrect(p, v_rect.zw, corner_radius(p, v_radii), v_style.w);\n"
    "    float fill = fill_coverage(d, v_style.w);\n"
    "    float rim = v_style.z * ring_coverage(fill, d, v_style.y);\n"
    "    vec2 at = clamp((p + v_rect.zw) / max(v_rect.zw * 2.0, vec2(1.0)), 0.0, 1.0);\n"
    "    vec4 col = mix(v_from, v_to, mix(at.x, at.y, v_style.x));\n"
    "    col = (vec4(rim) + col * max(fill - rim, 0.0)) * clip_cov(pt);\n"
    "    gl_FragColor = encode(col);\n"
    "}\n";

// PROG_GLASS: a lit glass surface or pill: a smooth outward normal, a wash from the top, a glow and a
// ring at the rim. a_rim is rim width, glow spread, glow strength and dispersion; a_lit is rim sheen,
// corner catch-light, wash, and the corner kind plus 4 for a pill.
// 7 attributes; 6 varying vectors (24 floats).
static const char k_glass_vs[] = VS_HEAD
    "attribute vec4 a_rect;\n"
    "attribute vec4 a_radii;\n"
    "attribute vec4 a_fill;\n"
    "attribute vec4 a_rim;\n"
    "attribute vec4 a_lit;\n"
    "attribute vec4 a_ink;\n"
    "varying vec4 v_rect;\n"
    "varying vec4 v_radii;\n"
    "varying vec4 v_fill;\n"
    "varying vec4 v_rim;\n"
    "varying vec4 v_lit;\n"
    "varying vec4 v_ink;\n"
    "void main() {\n"
    "    gl_Position = to_ndc(a_pos);\n"
    "    v_rect = a_rect;\n"
    "    v_radii = a_radii;\n"
    "    v_fill = a_fill;\n"
    "    v_rim = a_rim;\n"
    "    v_lit = a_lit;\n"
    "    v_ink = a_ink;\n"
    "}\n";
static const char k_glass_fs[] = FS_HEAD FS_RRECT FS_ENCODE
    "varying vec4 v_rect;\n"
    "varying vec4 v_radii;\n"
    "varying vec4 v_fill;\n"
    "varying vec4 v_rim;\n"
    "varying vec4 v_lit;\n"
    "varying vec4 v_ink;\n"
    "void main() {\n"
    "    vec2 pt = frag_pt();\n"
    "    vec2 hs = v_rect.zw;\n"
    "    vec2 p = pt - v_rect.xy;\n"
    "    float pill = step(3.5, v_lit.w);\n"
    "    float corner = v_lit.w - 4.0 * pill;\n"
    "    float d = sdf_rrect(p, hs, corner_radius(p, v_radii), corner);\n"
    "    float fill = fill_coverage(d, corner);\n"
    "    float max_rad = max(max(v_radii.x, v_radii.y), max(v_radii.z, v_radii.w));\n"
    "    vec2 k = min(vec2(max(max_rad * 1.25, 12.0)), max(hs * 0.85, vec2(2.0)));\n"
    "    vec2 n = exp(-max(hs - p, vec2(0.0)) / k) - exp(-max(hs + p, vec2(0.0)) / k);\n"
    "    n /= sqrt(dot(n, n) + 0.015);\n"
    "    float top = clamp(-n.y, 0.0, 1.0);\n"
    "    float bounce = clamp(n.y, 0.0, 1.0);\n"
    "    float diag = dot(n, vec2(0.649965, 0.759959));\n"
    "    float tl = pow(max(-diag, 1e-6), 2.1);\n"
    "    float br = pow(max(diag, 1e-6), 2.4);\n"
    // The highlight takes the rim's hue at full brightness: white when the rim is neutral.
    "    vec3 hi = vec3(1.0);\n"
    "    if (v_ink.a > 0.0005) {\n"
    "        hi = clamp(v_ink.rgb / v_ink.a, 0.0, 1.0);\n"
    "        hi /= max(max(hi.r, hi.g), max(hi.b, 0.001));\n"
    "    }\n"
    "    vec4 col = v_fill * fill;\n"
    // The wash is capped in points, so a tall sheet is lit no deeper than a button.
    "    float sheen = exp(-max(p.y + hs.y, 0.0) / min(max(hs.y * 2.0, 1.0) / 5.2, 6.0)) * v_lit.z * fill;\n"
    "    col = vec4(col.rgb + hi * sheen, clamp(col.a + sheen * 0.4, 0.0, 1.0));\n"
    "    float dir = mix(0.72 + 0.28 * top + 0.14 * bounce + v_lit.y * (0.25 * tl + 0.18 * br), 0.45 + 0.65 * top, pill);\n"
    "    float glow = exp(-max(-d, 0.0) / (max(v_rim.y, 1.0) * 0.36)) * fill * v_rim.z * dir;\n"
    "    float glow_a = clamp(glow * 0.82, 0.0, 0.88);\n"
    "    col = vec4(hi * glow, glow_a) + col * (1.0 - glow_a);\n"
    "    float ring = ring_coverage(fill, d, max(v_rim.x, 0.5));\n"
    "    dir = mix(0.45 + 0.55 * top + 0.25 * bounce + v_lit.x * (0.35 * tl + 0.22 * br), 0.30 + 0.85 * top, pill);\n"
    "    vec4 edge = v_ink * (ring * dir);\n"
    "    vec3 disp = vec3(clamp(-n.x, 0.0, 1.0), min(abs(n.y), 1.0) * 0.5, clamp(n.x, 0.0, 1.0));\n"
    "    edge.rgb += disp * (v_rim.w * ring * (0.35 + 0.65 * (tl + br)) * 0.35);\n"
    "    col = (edge + col * (1.0 - clamp(edge.a, 0.0, 1.0))) * clip_cov(pt);\n"
    "    gl_FragColor = encode(col);\n"
    "}\n";

// PROG_GLOW: a radial Gaussian glow filling its rect. a_fall is the Gaussian's exponent, its value at
// the rim, and one over the rest.
// 4 attributes; 3 varying vectors (11 floats).
static const char k_glow_vs[] = VS_HEAD
    "attribute vec4 a_rect;\n"
    "attribute vec4 a_fill;\n"
    "attribute vec3 a_fall;\n"
    "varying vec4 v_rect;\n"
    "varying vec4 v_fill;\n"
    "varying vec3 v_fall;\n"
    "void main() {\n"
    "    gl_Position = to_ndc(a_pos);\n"
    "    v_rect = a_rect;\n"
    "    v_fill = a_fill;\n"
    "    v_fall = a_fall;\n"
    "}\n";
static const char k_glow_fs[] = FS_HEAD FS_ENCODE
    "varying vec4 v_rect;\n"
    "varying vec4 v_fill;\n"
    "varying vec3 v_fall;\n"
    "void main() {\n"
    "    vec2 pt = frag_pt();\n"
    "    vec2 u = (pt - v_rect.xy) / max(v_rect.zw, vec2(0.0001));\n"
    "    float d2 = dot(u, u);\n"
    "    float fall = clamp((exp(-v_fall.x * d2) - v_fall.y) * v_fall.z, 0.0, 1.0) * max(1.0 - d2, 0.0);\n"
    "    gl_FragColor = encode(v_fill * (fall * clip_cov(pt)));\n"
    "}\n";

// What both glyph programs share. Blending sRGB bytes by coverage is what text wants, so the coverage
// transfer the wgpu renderer needs for its linear target (txb_text_coverage) has no place here.
// u_feather_inv is 64 over the run's packed feather, or 0 for text that does not fade.
#define FS_GLYPH \
    "uniform sampler2D u_atlas;\n" \
    "uniform vec4 u_atlas_swizzle;\n" \
    "uniform float u_feather_inv;\n" \
    "varying vec2 v_uv;\n" \
    "varying vec4 v_color;\n" \
    "float glyph_clip() {\n" \
    "    float cov = 1.0;\n" \
    "    if (u_clip_mode > 0.5) {\n" \
    "        vec2 pt = frag_pt();\n" \
    "        float fade = clamp(min(pt.y - u_clip_rect.y, u_clip_rect.w - pt.y) * u_feather_inv, 0.0, 1.0);\n" \
    "        cov = clip_cov(pt) * mix(1.0, fade, step(0.000001, u_feather_inv));\n" \
    "    }\n" \
    "    return cov;\n" \
    "}\n"

// PROG_GLYPH_REST: text on whole pixels. One texture sample.
// 3 attributes; 2 varying vectors (6 floats).
static const char k_glyph_rest_vs[] = VS_HEAD
    "attribute vec2 a_uv;\n"
    "attribute vec4 a_color;\n"
    "varying vec2 v_uv;\n"
    "varying vec4 v_color;\n"
    "void main() {\n"
    "    gl_Position = to_ndc(a_pos);\n"
    "    v_uv = a_uv;\n"
    "    v_color = a_color;\n"
    "}\n";
static const char k_glyph_rest_fs[] = FS_HEAD FS_GLYPH
    "void main() {\n"
    "    float cov = dot(texture2D(u_atlas, v_uv), u_atlas_swizzle);\n"
    "    gl_FragColor = v_color * (cov * glyph_clip());\n"
    "}\n";

// PROG_GLYPH_SHIFT: text between pixels (TextRun.shift): the glyph's bitmap moved right and down by
// v_frac of a pixel. v_cell is the pixel's place in the bitmap, v_size texels large; a texel outside it
// counts as empty, whatever the atlas holds there. Four texture samples.
// 6 attributes; 5 varying vectors (12 floats).
static const char k_glyph_shift_vs[] = VS_HEAD
    "attribute vec2 a_uv;\n"
    "attribute vec2 a_cell;\n"
    "attribute vec2 a_frac;\n"
    "attribute vec2 a_size;\n"
    "attribute vec4 a_color;\n"
    "varying vec2 v_uv;\n"
    "varying vec2 v_cell;\n"
    "varying vec2 v_frac;\n"
    "varying vec2 v_size;\n"
    "varying vec4 v_color;\n"
    "void main() {\n"
    "    gl_Position = to_ndc(a_pos);\n"
    "    v_uv = a_uv;\n"
    "    v_cell = a_cell;\n"
    "    v_frac = a_frac;\n"
    "    v_size = a_size;\n"
    "    v_color = a_color;\n"
    "}\n";
static const char k_glyph_shift_fs[] = FS_HEAD FS_GLYPH
    "uniform vec2 u_texel;\n"
    "varying vec2 v_cell;\n"
    "varying vec2 v_frac;\n"
    "varying vec2 v_size;\n"
    "void main() {\n"
    "    vec2 here = step(v_cell, v_size);\n"
    "    vec2 back = step(vec2(1.0), v_cell);\n"
    "    float c00 = dot(texture2D(u_atlas, v_uv), u_atlas_swizzle) * here.x * here.y;\n"
    "    float c10 = dot(texture2D(u_atlas, v_uv - vec2(u_texel.x, 0.0)), u_atlas_swizzle) * back.x * here.y;\n"
    "    float c01 = dot(texture2D(u_atlas, v_uv - vec2(0.0, u_texel.y)), u_atlas_swizzle) * here.x * back.y;\n"
    "    float c11 = dot(texture2D(u_atlas, v_uv - u_texel), u_atlas_swizzle) * back.x * back.y;\n"
    "    float cov = mix(mix(c00, c10, v_frac.x), mix(c01, c11, v_frac.x), v_frac.y);\n"
    "    gl_FragColor = v_color * (cov * glyph_clip());\n"
    "}\n";

// PROG_IMAGE: an uploaded image, straight-alpha sRGB, premultiplied and tinted. One texture sample.
// 3 attributes; 2 varying vectors (6 floats).
static const char k_image_vs[] = VS_HEAD
    "attribute vec2 a_uv;\n"
    "attribute vec4 a_tint;\n"
    "varying vec2 v_uv;\n"
    "varying vec4 v_tint;\n"
    "void main() {\n"
    "    gl_Position = to_ndc(a_pos);\n"
    "    v_uv = a_uv;\n"
    "    v_tint = a_tint;\n"
    "}\n";
static const char k_image_fs[] = FS_HEAD
    "uniform sampler2D u_image;\n"
    "varying vec2 v_uv;\n"
    "varying vec4 v_tint;\n"
    "void main() {\n"
    "    vec4 tex = texture2D(u_image, v_uv);\n"
    "    gl_FragColor = vec4(tex.rgb * tex.a, tex.a) * v_tint * clip_cov(frag_pt());\n"
    "}\n";

// PROG_STROKE_LINE: a straight stroke. a_seg is its start and its vector; a_win is half width, the
// window along it, and one over its squared length, negative for butt ends.
// 5 attributes; 4 varying vectors (16 floats).
static const char k_line_vs[] = VS_HEAD
    "attribute vec4 a_seg;\n"
    "attribute vec4 a_win;\n"
    "attribute vec4 a_fx;\n"
    "attribute vec4 a_color;\n"
    "varying vec4 v_seg;\n"
    "varying vec4 v_win;\n"
    "varying vec4 v_fx;\n"
    "varying vec4 v_color;\n"
    "void main() {\n"
    "    gl_Position = to_ndc(a_pos);\n"
    "    v_seg = a_seg;\n"
    "    v_win = a_win;\n"
    "    v_fx = a_fx;\n"
    "    v_color = a_color;\n"
    "}\n";
static const char k_line_fs[] = FS_HEAD FS_STROKE
    "varying vec4 v_seg;\n"
    "varying vec4 v_win;\n"
    "void main() {\n"
    "    vec2 pt = frag_pt();\n"
    "    vec2 p = pt - v_seg.xy;\n"
    "    float along = dot(p, v_seg.zw) * abs(v_win.w);\n"
    "    float t = clamp(along, v_win.y, v_win.z);\n"
    "    float inside = step(v_win.y, along) * step(along, v_win.z);\n"
    "    float keep = v_win.w < 0.0 ? inside : 1.0;\n"
    "    gl_FragColor = stroke_ink(v_win.x, length(p - v_seg.zw * t), t, v_fx.w, keep, pt);\n"
    "}\n";

// PROG_STROKE_BEZIER: a quadratic Bezier p0 + 2at + bt^2 stroked along its nearest point, found by five
// Newton steps from the middle. Its window [t0, t1] and the window's ends e0 and e1 are worked out on
// the CPU, and so are the constants of its arc length, which feathering and dashes follow: s is
// k * arc_int(x) + c, with x = dot(a + tb, b) * m, or t itself when k is 0. a_a is p0 and a, a_b is b
// and e0, a_c is e1, half width and k, a_win is t0, t1, m and c; a_fx.w is the duty, plus 2 for butt ends.
// 7 attributes; 6 varying vectors (24 floats).
static const char k_bezier_vs[] = VS_HEAD
    "attribute vec4 a_a;\n"
    "attribute vec4 a_b;\n"
    "attribute vec4 a_c;\n"
    "attribute vec4 a_win;\n"
    "attribute vec4 a_fx;\n"
    "attribute vec4 a_color;\n"
    "varying vec4 v_a;\n"
    "varying vec4 v_b;\n"
    "varying vec4 v_c;\n"
    "varying vec4 v_win;\n"
    "varying vec4 v_fx;\n"
    "varying vec4 v_color;\n"
    "void main() {\n"
    "    gl_Position = to_ndc(a_pos);\n"
    "    v_a = a_a;\n"
    "    v_b = a_b;\n"
    "    v_c = a_c;\n"
    "    v_win = a_win;\n"
    "    v_fx = a_fx;\n"
    "    v_color = a_color;\n"
    "}\n";
static const char k_bezier_fs[] = FS_HEAD FS_STROKE
    "varying vec4 v_a;\n"
    "varying vec4 v_b;\n"
    "varying vec4 v_c;\n"
    "varying vec4 v_win;\n"
    "void main() {\n"
    "    vec2 pt = frag_pt();\n"
    "    vec2 p = pt - v_a.xy;\n"
    "    vec2 a = v_a.zw;\n"
    "    vec2 b = v_b.xy;\n"
    "    float t = 0.5;\n"
    "    for (int i = 0; i < 5; i++) {\n"
    "        vec2 g = a + t * b;\n"
    "        t = clamp(t - 2.0 * dot(t * (a + g) - p, g) / (4.0 * dot(g, g) + 0.00001), 0.0, 1.0);\n"
    "    }\n"
    "    float d = length(t * (2.0 * a + t * b) - p);\n"
    "    float inside = step(v_win.x, t) * step(t, v_win.y);\n"
    "    float butt = step(1.5, v_fx.w);\n"
    "    float keep = 1.0;\n"
    "    if (butt > 0.5) {\n"
    "        keep = inside;\n"
    "        if (t <= 0.0 && dot(p, a) < 0.0) { keep = 0.0; }\n"
    "        if (t >= 1.0 && dot(p - 2.0 * a - b, a + b) > 0.0) { keep = 0.0; }\n"
    "    } else {\n"
    "        float d0 = length(pt - v_b.zw);\n"
    "        float d1 = length(pt - v_c.xy);\n"
    "        d = inside > 0.5 ? min(d, min(d0, d1)) : min(d0, d1);\n"
    "        t = inside > 0.5 ? t : clamp(d0 <= d1 ? v_win.x : v_win.y, 0.0, 1.0);\n"
    "    }\n"
    "    float s = t;\n"
    "    if (v_c.w > 0.0) {\n"
    "        float x = dot(a + t * b, b) * v_win.z;\n"
    "        float r = sqrt(x * x + 1.0);\n"
    // A hair below 0 would wrap round to the end of a dash.
    "        s = clamp(v_c.w * (x * r + sign(x) * log(abs(x) + r)) + v_win.w, 0.0, 1.0);\n"
    "    }\n"
    "    gl_FragColor = stroke_ink(v_c.z, d, s, v_fx.w - 2.0 * butt, keep, pt);\n"
    "}\n";

// PROG_STROKE_ARC: a circle arc. a_arc is centre, radius and half width; a_ang is start angle, one over
// the signed sweep and the window; a_ends is the window's two ends; a_fx.w is as for a Bezier.
// 6 attributes; 5 varying vectors (20 floats).
static const char k_arc_vs[] = VS_HEAD
    "attribute vec4 a_arc;\n"
    "attribute vec4 a_ang;\n"
    "attribute vec4 a_ends;\n"
    "attribute vec4 a_fx;\n"
    "attribute vec4 a_color;\n"
    "varying vec4 v_arc;\n"
    "varying vec4 v_ang;\n"
    "varying vec4 v_ends;\n"
    "varying vec4 v_fx;\n"
    "varying vec4 v_color;\n"
    "void main() {\n"
    "    gl_Position = to_ndc(a_pos);\n"
    "    v_arc = a_arc;\n"
    "    v_ang = a_ang;\n"
    "    v_ends = a_ends;\n"
    "    v_fx = a_fx;\n"
    "    v_color = a_color;\n"
    "}\n";
static const char k_arc_fs[] = FS_HEAD FS_STROKE
    "varying vec4 v_arc;\n"
    "varying vec4 v_ang;\n"
    "varying vec4 v_ends;\n"
    "void main() {\n"
    "    vec2 pt = frag_pt();\n"
    "    vec2 v = pt - v_arc.xy;\n"
    "    float d = abs(length(v) - v_arc.z);\n"
    // How far round the sweep the point is, measured the way the sweep runs, so one past 180 degrees
    // stays whole.
    "    float ang = v_ang.x;\n"
    "    if (dot(v, v) > 1e-12) { ang = atan(v.y, v.x); }\n"
    "    float t = mod((ang - v_ang.x) * sign(v_ang.y), 6.2831853) * abs(v_ang.y);\n"
    "    float inside = step(v_ang.z, t) * step(t, v_ang.w);\n"
    "    float butt = step(1.5, v_fx.w);\n"
    "    float d0 = length(pt - v_ends.xy);\n"
    "    float d1 = length(pt - v_ends.zw);\n"
    "    float keep = 1.0;\n"
    "    if (butt > 0.5) {\n"
    "        keep = inside;\n"
    "    } else if (inside < 0.5) {\n"
    "        d = min(d0, d1);\n"
    "        t = d0 <= d1 ? v_ang.z : v_ang.w;\n"
    "    }\n"
    "    gl_FragColor = stroke_ink(v_arc.w, d, t, v_fx.w - 2.0 * butt, keep, pt);\n"
    "}\n";

// PROG_TRI: a triangle with a colour at each corner, premultiplied so a corner can fade to nothing.
// 2 attributes; 1 varying vector (4 floats).
static const char k_tri_fs[] = FS_HEAD
    "varying vec4 v_color;\n"
    "void main() {\n"
    "    gl_FragColor = v_color * clip_cov(frag_pt());\n"
    "}\n";

enum {
    PROG_SOLID_RECT, PROG_RRECT, PROG_SHADOW, PROG_GRADIENT, PROG_GLASS, PROG_GLOW,
    PROG_GLYPH_REST, PROG_GLYPH_SHIFT, PROG_IMAGE,
    PROG_STROKE_LINE, PROG_STROKE_BEZIER, PROG_STROKE_ARC, PROG_TRI,
    PROG_COUNT
};

// The vertices of each program. Everything but pos, uv and cell is the same at an instance's corners.
// Byte colours are premultiplied sRGB, exactly what an opaque one leaves in the framebuffer.
typedef struct { float pos[2]; uint8_t rgba[4]; } ColorVert;
typedef struct { float pos[2], rect[4], radii[4], style[2]; uint8_t fill[4], ink[4]; } RRectVert;
typedef struct { float pos[2], rect[4], radii[4], shadow[4]; } ShadowVert;
typedef struct { float pos[2], rect[4], radii[4], from[4], to[4], style[4]; } GradientVert;
typedef struct { float pos[2], rect[4], radii[4], fill[4], rim[4], lit[4], ink[4]; } GlassVert;
typedef struct { float pos[2], rect[4], fill[4], fall[3]; } GlowVert;
typedef struct { float pos[2], uv[2]; uint8_t rgba[4]; } TexVert;
typedef struct { float pos[2], uv[2], cell[2], frac[2], size[2]; uint8_t rgba[4]; } ShiftVert;
typedef struct { float pos[2], seg[4], win[4], fx[4]; uint8_t rgba[4]; } LineVert;
typedef struct { float pos[2], a[4], b[4], c[4], win[4], fx[4]; uint8_t rgba[4]; } BezierVert;
typedef struct { float pos[2], arc[4], ang[4], ends[4], fx[4]; uint8_t rgba[4]; } ArcVert;

#define MAX_ATTRIBS 8u

typedef struct {
    const char *name;
    uint8_t     size, bytes;
    uint16_t    off;
} Attrib;

typedef struct {
    const char *name, *vs, *fs;
    uint16_t    stride;
    bool        tris;
    // Location i is attribs[i]; the list ends at the first without a name.
    Attrib      attribs[MAX_ATTRIBS];
} ProgDef;

#define F32(name, T, field) { name, (uint8_t)(sizeof(((T *)0)->field) / sizeof(float)), 0, offsetof(T, field) }
#define U8(name, T, field)  { name, 4, 1, offsetof(T, field) }

static const ProgDef k_progs[PROG_COUNT] = {
    [PROG_SOLID_RECT] = { "solid_rect", k_solid_vs, k_solid_fs, sizeof(ColorVert), false, {
        F32("a_pos", ColorVert, pos), U8("a_color", ColorVert, rgba) } },
    [PROG_RRECT] = { "rrect", k_rrect_vs, k_rrect_fs, sizeof(RRectVert), false, {
        F32("a_pos", RRectVert, pos), F32("a_rect", RRectVert, rect), F32("a_radii", RRectVert, radii),
        F32("a_style", RRectVert, style), U8("a_fill", RRectVert, fill), U8("a_ink", RRectVert, ink) } },
    [PROG_SHADOW] = { "shadow", k_shadow_vs, k_shadow_fs, sizeof(ShadowVert), false, {
        F32("a_pos", ShadowVert, pos), F32("a_rect", ShadowVert, rect), F32("a_radii", ShadowVert, radii),
        F32("a_shadow", ShadowVert, shadow) } },
    [PROG_GRADIENT] = { "gradient", k_gradient_vs, k_gradient_fs, sizeof(GradientVert), false, {
        F32("a_pos", GradientVert, pos), F32("a_rect", GradientVert, rect), F32("a_radii", GradientVert, radii),
        F32("a_from", GradientVert, from), F32("a_to", GradientVert, to), F32("a_style", GradientVert, style) } },
    [PROG_GLASS] = { "glass", k_glass_vs, k_glass_fs, sizeof(GlassVert), false, {
        F32("a_pos", GlassVert, pos), F32("a_rect", GlassVert, rect), F32("a_radii", GlassVert, radii),
        F32("a_fill", GlassVert, fill), F32("a_rim", GlassVert, rim), F32("a_lit", GlassVert, lit),
        F32("a_ink", GlassVert, ink) } },
    [PROG_GLOW] = { "glow", k_glow_vs, k_glow_fs, sizeof(GlowVert), false, {
        F32("a_pos", GlowVert, pos), F32("a_rect", GlowVert, rect), F32("a_fill", GlowVert, fill),
        F32("a_fall", GlowVert, fall) } },
    [PROG_GLYPH_REST] = { "glyph_rest", k_glyph_rest_vs, k_glyph_rest_fs, sizeof(TexVert), false, {
        F32("a_pos", TexVert, pos), F32("a_uv", TexVert, uv), U8("a_color", TexVert, rgba) } },
    [PROG_GLYPH_SHIFT] = { "glyph_shift", k_glyph_shift_vs, k_glyph_shift_fs, sizeof(ShiftVert), false, {
        F32("a_pos", ShiftVert, pos), F32("a_uv", ShiftVert, uv), F32("a_cell", ShiftVert, cell),
        F32("a_frac", ShiftVert, frac), F32("a_size", ShiftVert, size), U8("a_color", ShiftVert, rgba) } },
    [PROG_IMAGE] = { "image", k_image_vs, k_image_fs, sizeof(TexVert), false, {
        F32("a_pos", TexVert, pos), F32("a_uv", TexVert, uv), U8("a_tint", TexVert, rgba) } },
    [PROG_STROKE_LINE] = { "stroke_line", k_line_vs, k_line_fs, sizeof(LineVert), false, {
        F32("a_pos", LineVert, pos), F32("a_seg", LineVert, seg), F32("a_win", LineVert, win),
        F32("a_fx", LineVert, fx), U8("a_color", LineVert, rgba) } },
    [PROG_STROKE_BEZIER] = { "stroke_bezier", k_bezier_vs, k_bezier_fs, sizeof(BezierVert), false, {
        F32("a_pos", BezierVert, pos), F32("a_a", BezierVert, a), F32("a_b", BezierVert, b),
        F32("a_c", BezierVert, c), F32("a_win", BezierVert, win), F32("a_fx", BezierVert, fx),
        U8("a_color", BezierVert, rgba) } },
    [PROG_STROKE_ARC] = { "stroke_arc", k_arc_vs, k_arc_fs, sizeof(ArcVert), false, {
        F32("a_pos", ArcVert, pos), F32("a_arc", ArcVert, arc), F32("a_ang", ArcVert, ang),
        F32("a_ends", ArcVert, ends), F32("a_fx", ArcVert, fx), U8("a_color", ArcVert, rgba) } },
    [PROG_TRI] = { "tri", k_solid_vs, k_tri_fs, sizeof(ColorVert), true, {
        F32("a_pos", ColorVert, pos), U8("a_color", ColorVert, rgba) } },
};

// ---- The renderer ----

// Instances each CPU array starts with; a larger frame grows it.
#define INITIAL_QUADS       4096u
#define INITIAL_TRIS        4096u
#define INITIAL_STROKES     4096u
#define INITIAL_IMAGE_INSTS 1024u
#define MAX_GLYPHS          32768u
#define MAX_CLIPS           16384u
_Static_assert(MAX_CLIPS == UI_CLIP_CAP, "MAX_CLIPS must match ui_clips.h UI_CLIP_CAP");
// Image ids are 1..MAX_IMAGES; 0 names none.
#define MAX_IMAGES          256u

// Quads (or triangles) in one draw call. 16-bit indices reach 16384 quads; this keeps the index buffer
// at 48 KiB. A program with large vertices fills VERT_BYTES first.
#define MAX_BATCH_QUADS     4096u
#define VERT_BYTES          (512u * 1024u)
_Static_assert(MAX_BATCH_QUADS * 4u <= 65536u, "a batch's vertices must fit 16-bit indices");
// A rect with at least this many plain pixels inside its edges draws them with PROG_SOLID_RECT: they
// cost far more in PROG_RRECT than the extra draw call does.
#define SPLIT_MIN_PX        16384.0f
#define TWO_PI              6.28318530717958647692f

enum { BLEND_OVER, BLEND_PUNCH, BLEND_NONE };
enum { ALIGN_QUADS, ALIGN_TRIS, ALIGN_RUNS, ALIGN_STROKES, ALIGN_IMAGES, ALIGN_SLOTS };

typedef struct { float x0, y0, x1, y1; } Box;

// One instance's clip: `px` is the whole pixels it leaves, inside the target. Only a rounded or
// feathered one needs more than that, and then only where an instance reaches a corner or an edge.
typedef struct {
    Box   px, pt;
    float radii[4];
    float feather_inv;
    bool  active, rounded;
} Clip;

// What a batch's shader and scissor are told of its clip; all zero for none. Floats only, so two compare
// as bytes.
typedef struct {
    float mode, feather_inv;
    Box   px, pt;
    float radii[4];
} ClipState;

typedef struct {
    GLuint   id;
    bool     failed;
    uint32_t frame_serial, clip_serial;
    GLint    u_viewport, u_target_px, u_inv_px_to_pt, u_cov_k, u_stroke_k, u_shadow_exp;
    GLint    u_clip_rect, u_clip_radii, u_clip_mode, u_feather_inv, u_texel, u_atlas_swizzle;
} Prog;

typedef struct {
    uint32_t  prog, blend, units;
    GLuint    tex;
    ClipState clip;
} Batch;

typedef struct { uint64_t bits; uint8_t rgba[4]; } InkEntry;

typedef struct UiGles2 {
    UiGpu            base;
    UiLinuxPostPass  post_next;
    void            *post_ctx;
    const EglLib    *egl;
    const GlLib     *gl;
    UiSurfaceKind    kind;
    void            *wl_display, *wl_surface;
    uint32_t         xcb_window;
    EGLDisplay       dpy;
    EGLConfig        cfg;
    EGLContext       egl_ctx;
    EGLSurface       egl_surf;
    WlEglWindow     *wl_win;
    uint32_t         win_w, win_h;
    bool             headless, transparent, theme_light, lost;
    bool             has_surfaceless, has_damage, has_discard;
    // The next frame makes a new EGLSurface.
    bool             surf_retired;
    uint32_t         width_pt, height_pt, px_w, px_h, max_dim;
    float            scale;
    // Pixels per point and points per pixel of this frame's target.
    float            kx, ky, ix, iy;
    // Half a pixel in points: how far coverage ramps either side of an edge.
    float            aa;

    GLuint           vbo, ebo, atlas_tex, fbo, fbo_tex;
    GLenum           atlas_fmt;
    bool             atlas_stale;
    Prog             progs[PROG_COUNT];
    GLuint           images[MAX_IMAGES + UI_MAX_EXTERNAL];

    // What the context is set to, so a batch only sends what changed.
    uint32_t         cur_prog, cur_blend, attrib_mask, frame_serial, clip_serial;
    GLuint           cur_tex;
    ClipState        cur_clip;
    float            shadow_exp;
    Batch            batch;
    uint8_t         *verts;

    UiText          *text;
    QuadInst        *quads;
    TriInst         *tris;
    StrokeInst      *strokes;
    ImageInst       *imgs;
    GlyphInst       *glyphs;
    ClipRect        *clips;
    uint32_t         quad_cap, tri_cap, stroke_cap, image_cap, clip_count;
    void            *aligned[ALIGN_SLOTS];
    size_t           aligned_cap[ALIGN_SLOTS];
    uint32_t         icon_run_prefix;
    bool             short_reported, error_reported;
    // Encoded colours by the bits they came in: a frame has few, and each costs three powf.
    InkEntry         inks[256];
} UiGles2;

static const UiGpuBackend g_gles2_backend;
static void gles2_destroy(UiGpu *base);

static uint64_t gles2_now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000uLL + (uint64_t)ts.tv_nsec;
}

static float minf(float a, float b) { return a < b ? a : b; }
static float maxf(float a, float b) { return a > b ? a : b; }
static float clamp01(float v) { return v > 0.0f ? (v < 1.0f ? v : 1.0f) : 0.0f; }

// The ABI's instances are 16-byte aligned, and ARM's vector loads fault when they are not; malloc
// promises 8 there. Contents are left unset.
static void *gles2_alloc(size_t n, size_t stride) {
    void *p = NULL;
    if (n == 0u || n > SIZE_MAX / stride) return NULL;
    return posix_memalign(&p, 64u, n * stride) == 0 ? p : NULL;
}

// ---- Colours and half floats ----

// Works on the bits, so it needs no half-float hardware or runtime support, both missing on some ARMv7
// and x86_64 builds.
static float f16_bits_to_f32(uint16_t h) {
#if defined(__FLT16_MANT_DIG__) && (defined(__aarch64__) || defined(__F16C__))
    _Float16 half;
    memcpy(&half, &h, sizeof(half));
    return (float)half;
#else
    uint32_t sign = (uint32_t)(h & 0x8000u) << 16u;
    uint32_t exp = (h >> 10u) & 0x1Fu, man = h & 0x3FFu, bits;
    if (exp == 0u) {
        float tiny = (float)man * 0x1p-24f;
        return sign ? -tiny : tiny;
    }
    bits = sign | (exp == 31u ? 0x7F800000u : (exp + 112u) << 23u) | (man << 13u);
    float f;
    memcpy(&f, &bits, sizeof(f));
    return f;
#endif
}

// `v` is a blood_f16x4, _Float16 or uint16_t lanes alike.
static void f16x4_get(float out[4], const void *v) {
    uint16_t h[4];
    memcpy(h, v, sizeof(h));
    for (int i = 0; i < 4; i++) out[i] = f16_bits_to_f32(h[i]);
}

static void f16x2_get(float out[2], const void *v) {
    uint16_t h[2];
    memcpy(h, v, sizeof(h));
    for (int i = 0; i < 2; i++) out[i] = f16_bits_to_f32(h[i]);
}

static float lin_to_srgb(float c) {
    return c <= 0.0031308f ? c * 12.92f : 1.055f * powf(c, 1.0f / 2.4f) - 0.055f;
}

// A linear premultiplied half-float colour as premultiplied sRGB bytes.
static void gles2_ink(UiGles2 *g, const void *f16x4, uint8_t out[4]) {
    uint64_t bits;
    memcpy(&bits, f16x4, sizeof(bits));
    // An empty entry has bits 0 and transparent black, which is right for that colour.
    InkEntry *e = &g->inks[(bits * 0x9E3779B97F4A7C15uLL) >> 56u];
    if (e->bits != bits) {
        float c[4];
        f16x4_get(c, f16x4);
        float a = clamp01(c[3]);
        e->bits = bits;
        for (int i = 0; i < 3; i++) {
            e->rgba[i] = a > 0.0005f ? (uint8_t)(lin_to_srgb(clamp01(c[i] / a)) * a * 255.0f + 0.5f) : 0u;
        }
        e->rgba[3] = a > 0.0005f ? (uint8_t)(a * 255.0f + 0.5f) : 0u;
    }
    memcpy(out, e->rgba, 4u);
}

// A linear premultiplied colour for the shaders that light or mix it, with no NaN or infinity in it.
static void gles2_linear_ink(float out[4], const void *f16x4) {
    f16x4_get(out, f16x4);
    for (int i = 0; i < 4; i++) out[i] = out[i] > 0.0f ? minf(out[i], 64.0f) : 0.0f;
}

// ---- Boxes and clips ----

static bool box_empty(Box b) { return !(b.x1 > b.x0 && b.y1 > b.y0); }

static Box box_and(Box a, Box b) {
    return (Box){ maxf(a.x0, b.x0), maxf(a.y0, b.y0), minf(a.x1, b.x1), minf(a.y1, b.y1) };
}

static Box box_grow(Box b, float by) {
    return (Box){ b.x0 - by, b.y0 - by, b.x1 + by, b.y1 + by };
}

// The pixels whose centres lie in the half-open box: what a sharp edge covers, so boxes that share an
// edge neither overlap nor leave a gap.
static Box px_covered(const UiGles2 *g, Box pt) {
    return (Box){ ceilf(pt.x0 * g->kx - 0.5f), ceilf(pt.y0 * g->ky - 0.5f),
                  ceilf(pt.x1 * g->kx - 0.5f), ceilf(pt.y1 * g->ky - 0.5f) };
}

// Every pixel the box touches.
static Box px_touched(const UiGles2 *g, Box pt) {
    return (Box){ floorf(pt.x0 * g->kx), floorf(pt.y0 * g->ky), ceilf(pt.x1 * g->kx), ceilf(pt.y1 * g->ky) };
}

static Box px_target(const UiGles2 *g) {
    return (Box){ 0.0f, 0.0f, (float)g->px_w, (float)g->px_h };
}

// `radii` is NULL for an instance's own rectangle and set for a ClipRect, whose bounds are stricter
// (clipped and clip_coverage in shaders.wgsl.inc). An all-zero rect clips nothing.
static Clip gles2_clip(const UiGles2 *g, const float rect[4], const float *radii, float feather_inv) {
    Clip c = { .px = px_target(g) };
    if (rect[0] == 0.0f && rect[1] == 0.0f && rect[2] == 0.0f && rect[3] == 0.0f) return c;
    if (!isfinite(rect[0]) || !isfinite(rect[1]) || !(rect[2] > 0.0f && rect[3] > 0.0f) ||
        (radii && !(rect[2] < 1e9f && rect[3] < 1e9f))) {
        c.px = (Box){ 0 };
        return c;
    }
    c.active = true;
    c.pt = (Box){ rect[0], rect[1], rect[0] + rect[2], rect[1] + rect[3] };
    c.feather_inv = feather_inv;
    for (int i = 0; radii && i < 4; i++) {
        if (!(radii[i] > 0.01f && radii[i] < 1e9f)) continue;
        c.radii[i] = radii[i];
        c.rounded = true;
    }
    Box px = px_covered(g, c.pt);
    // A rounded clip's edges are soft: a pixel centred right on the far ones is half inside.
    if (c.rounded) {
        px.x1 = floorf(c.pt.x1 * g->kx - 0.5f) + 1.0f;
        px.y1 = floorf(c.pt.y1 * g->ky - 0.5f) + 1.0f;
    }
    c.px = box_and(px, c.px);
    return c;
}

static Clip gles2_clip_slot(const UiGles2 *g, uint32_t slot, float feather_inv) {
    if (slot >= g->clip_count) return (Clip){ .px = px_target(g) };
    float rect[4], radii[4];
    memcpy(rect, &g->clips[slot].rect, sizeof(rect));
    memcpy(radii, &g->clips[slot].radii, sizeof(radii));
    return gles2_clip(g, rect, radii, feather_inv);
}

static Clip gles2_clip_of(const UiGles2 *g, uint32_t flags, const void *f32x4) {
    if ((flags & UI_FLAG_CLIP_INDEX) != 0u) return gles2_clip_slot(g, flags >> 16u, 0.0f);
    float rect[4];
    memcpy(rect, f32x4, sizeof(rect));
    return gles2_clip(g, rect, NULL, 0.0f);
}

// Whether any pixel of `b` is less than fully inside a rounded clip.
static bool gles2_clip_rounds(const UiGles2 *g, const Clip *c, Box b) {
    if (!c->rounded) return false;
    // The outermost pixel centres, as distances in from the clip's edges.
    float l = (b.x0 + 0.5f) * g->ix - c->pt.x0, r = c->pt.x1 - (b.x1 - 0.5f) * g->ix;
    float t = (b.y0 + 0.5f) * g->iy - c->pt.y0, bot = c->pt.y1 - (b.y1 - 0.5f) * g->iy;
    float full = g->aa * 0.998f;
    if (minf(minf(l, r), minf(t, bot)) < full) return true;
    const float dx[4] = { l, r, r, l }, dy[4] = { t, t, bot, bot };
    for (int i = 0; i < 4; i++) {
        float x = c->radii[i] - dx[i], y = c->radii[i] - dy[i];
        if (x > 0.0f && y > 0.0f && sqrtf(x * x + y * y) - c->radii[i] > -full) return true;
    }
    return false;
}

// The clip state for geometry already cut to c->px and covering the pixels `b`.
static ClipState gles2_clip_state(const UiGles2 *g, const Clip *c, Box b) {
    ClipState s = { 0 };
    if (!c->active) return s;
    if (gles2_clip_rounds(g, c, b)) s.mode = 2.0f;
    if (c->feather_inv > 0.0f) {
        float t = (b.y0 + 0.5f) * g->iy - c->pt.y0, bot = c->pt.y1 - (b.y1 - 0.5f) * g->iy;
        if (minf(t, bot) * c->feather_inv < 1.0f) {
            s.feather_inv = c->feather_inv;
            s.mode = maxf(s.mode, 1.0f);
        }
    }
    if (s.mode > 0.0f) {
        s.px = c->px;
        s.pt = c->pt;
        memcpy(s.radii, c->radii, sizeof(s.radii));
    }
    return s;
}

// ---- Programs and batches ----

static GLuint gles2_compile(const GlLib *gl, GLenum type, const char *name, const char *src) {
    GLuint sh = gl->glCreateShader(type);
    if (!sh) return 0u;
    gl->glShaderSource(sh, 1, &src, NULL);
    gl->glCompileShader(sh);
    GLint ok = 0;
    gl->glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
    if (ok) return sh;
    char log[1024] = { 0 };
    gl->glGetShaderInfoLog(sh, (GLsizei)sizeof(log) - 1, NULL, log);
    fprintf(stderr, "ui gles2: the %s %s shader does not compile: %s\n", name,
            type == GL_VERTEX_SHADER ? "vertex" : "fragment", log);
    gl->glDeleteShader(sh);
    return 0u;
}

static bool gles2_build_prog(UiGles2 *g, uint32_t ix) {
    const GlLib *gl = g->gl;
    const ProgDef *def = &k_progs[ix];
    Prog *p = &g->progs[ix];
    // One that does not build is not tried again every frame.
    p->failed = true;
    GLuint vs = gles2_compile(gl, GL_VERTEX_SHADER, def->name, def->vs);
    GLuint fs = vs ? gles2_compile(gl, GL_FRAGMENT_SHADER, def->name, def->fs) : 0u;
    GLuint id = fs ? gl->glCreateProgram() : 0u;
    GLint ok = 0;
    if (id) {
        gl->glAttachShader(id, vs);
        gl->glAttachShader(id, fs);
        for (uint32_t i = 0; i < MAX_ATTRIBS && def->attribs[i].name; i++) {
            gl->glBindAttribLocation(id, i, def->attribs[i].name);
        }
        gl->glLinkProgram(id);
        gl->glGetProgramiv(id, GL_LINK_STATUS, &ok);
        if (!ok) {
            char log[1024] = { 0 };
            gl->glGetProgramInfoLog(id, (GLsizei)sizeof(log) - 1, NULL, log);
            fprintf(stderr, "ui gles2: the %s program does not link: %s\n", def->name, log);
            gl->glDeleteProgram(id);
        }
    }
    // The program keeps its shaders as long as it needs them.
    if (vs) gl->glDeleteShader(vs);
    if (fs) gl->glDeleteShader(fs);
    if (!ok) return false;
    *p = (Prog){
        .id = id,
        .u_viewport = gl->glGetUniformLocation(id, "u_viewport"),
        .u_target_px = gl->glGetUniformLocation(id, "u_target_px"),
        .u_inv_px_to_pt = gl->glGetUniformLocation(id, "u_inv_px_to_pt"),
        .u_cov_k = gl->glGetUniformLocation(id, "u_cov_k"),
        .u_stroke_k = gl->glGetUniformLocation(id, "u_stroke_k"),
        .u_shadow_exp = gl->glGetUniformLocation(id, "u_shadow_exp"),
        .u_clip_rect = gl->glGetUniformLocation(id, "u_clip_rect"),
        .u_clip_radii = gl->glGetUniformLocation(id, "u_clip_radii"),
        .u_clip_mode = gl->glGetUniformLocation(id, "u_clip_mode"),
        .u_feather_inv = gl->glGetUniformLocation(id, "u_feather_inv"),
        .u_texel = gl->glGetUniformLocation(id, "u_texel"),
        .u_atlas_swizzle = gl->glGetUniformLocation(id, "u_atlas_swizzle"),
    };
    // Every texture is on unit 0, where samplers start; set anyway for drivers that disagree.
    gl->glUseProgram(id);
    GLint tex = gl->glGetUniformLocation(id, ix == PROG_IMAGE ? "u_image" : "u_atlas");
    if (tex >= 0) gl->glUniform1i(tex, 0);
    return true;
}

// Makes program ix current with its vertex layout, and sends the uniforms that changed since it last
// drew. Attribute arrays the layout does not use are switched off.
static bool gles2_use_prog(UiGles2 *g, uint32_t ix) {
    const GlLib *gl = g->gl;
    const ProgDef *def = &k_progs[ix];
    Prog *p = &g->progs[ix];
    if (!p->id) {
        g->cur_prog = PROG_COUNT;
        if (p->failed || !gles2_build_prog(g, ix)) return false;
    }
    if (g->cur_prog != ix) {
        gl->glUseProgram(p->id);
        uint32_t want = 0u;
        for (uint32_t i = 0; i < MAX_ATTRIBS && def->attribs[i].name; i++) want |= 1u << i;
        for (uint32_t i = 0; i < MAX_ATTRIBS; i++) {
            uint32_t bit = 1u << i;
            if ((want & bit) && !(g->attrib_mask & bit)) gl->glEnableVertexAttribArray(i);
            if (!(want & bit) && (g->attrib_mask & bit)) gl->glDisableVertexAttribArray(i);
            if (!(want & bit)) continue;
            const Attrib *a = &def->attribs[i];
            gl->glVertexAttribPointer(i, a->size, a->bytes ? GL_UNSIGNED_BYTE : GL_FLOAT, a->bytes ? GL_TRUE : GL_FALSE,
                                      def->stride, (const void *)(uintptr_t)a->off);
        }
        g->attrib_mask = want;
        g->cur_prog = ix;
    }
    if (p->frame_serial != g->frame_serial) {
        p->frame_serial = g->frame_serial;
        gl->glUniform2f(p->u_viewport, (float)g->width_pt, (float)g->height_pt);
        if (p->u_target_px >= 0) gl->glUniform2f(p->u_target_px, (float)g->px_w, (float)g->px_h);
        if (p->u_inv_px_to_pt >= 0) gl->glUniform2f(p->u_inv_px_to_pt, g->ix, g->iy);
        // One over the width of a coverage ramp: a pixel for edges, three quarters for strokes.
        if (p->u_cov_k >= 0) gl->glUniform1f(p->u_cov_k, 0.5f / g->aa);
        if (p->u_stroke_k >= 0) gl->glUniform1f(p->u_stroke_k, maxf(g->scale, 1.0f) / 0.75f);
        if (p->u_shadow_exp >= 0) gl->glUniform1f(p->u_shadow_exp, g->shadow_exp);
        if (p->u_texel >= 0) gl->glUniform2f(p->u_texel, 1.0f / (float)UI_ATLAS_DIM, 1.0f / (float)UI_ATLAS_DIM);
        // The atlas's one channel reads back as red or as alpha.
        bool red = g->atlas_fmt == GL_RED_EXT;
        if (p->u_atlas_swizzle >= 0) gl->glUniform4f(p->u_atlas_swizzle, red ? 1.0f : 0.0f, 0.0f, 0.0f, red ? 0.0f : 1.0f);
    }
    if (p->clip_serial != g->clip_serial) {
        p->clip_serial = g->clip_serial;
        const ClipState *c = &g->cur_clip;
        if (p->u_clip_mode >= 0) gl->glUniform1f(p->u_clip_mode, c->mode);
        if (p->u_clip_rect >= 0) gl->glUniform4f(p->u_clip_rect, c->pt.x0, c->pt.y0, c->pt.x1, c->pt.y1);
        if (p->u_clip_radii >= 0) gl->glUniform4f(p->u_clip_radii, c->radii[0], c->radii[1], c->radii[2], c->radii[3]);
        if (p->u_feather_inv >= 0) gl->glUniform1f(p->u_feather_inv, c->feather_inv);
    }
    return true;
}

static void gles2_set_clip(UiGles2 *g, const ClipState *c) {
    if (memcmp(&g->cur_clip, c, sizeof(*c)) == 0) return;
    const GlLib *gl = g->gl;
    bool was = g->cur_clip.mode > 0.0f, now = c->mode > 0.0f;
    g->cur_clip = *c;
    g->clip_serial++;
    if (now && !was) gl->glEnable(GL_SCISSOR_TEST);
    if (!now && was) gl->glDisable(GL_SCISSOR_TEST);
    if (!now) return;
    // GL counts rows from the bottom.
    GLint x = (GLint)c->px.x0, y = (GLint)c->px.y0;
    GLint w = (GLint)(c->px.x1 - c->px.x0), h = (GLint)(c->px.y1 - c->px.y0);
    gl->glScissor(x, (GLint)g->px_h - (y + h), w > 0 ? w : 0, h > 0 ? h : 0);
}

static void gles2_set_blend(UiGles2 *g, uint32_t blend) {
    if (g->cur_blend == blend) return;
    const GlLib *gl = g->gl;
    if (blend == BLEND_NONE) gl->glDisable(GL_BLEND);
    else if (g->cur_blend == BLEND_NONE) gl->glEnable(GL_BLEND);
    if (blend != BLEND_NONE) gl->glBlendFunc(blend == BLEND_PUNCH ? GL_ZERO : GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    g->cur_blend = blend;
}

static void gles2_flush(UiGles2 *g) {
    const GlLib *gl = g->gl;
    Batch *b = &g->batch;
    uint32_t units = b->units;
    b->units = 0u;
    if (units == 0u) return;
    const ProgDef *def = &k_progs[b->prog];
    gles2_set_clip(g, &b->clip);
    if (!gles2_use_prog(g, b->prog)) return;
    gles2_set_blend(g, b->blend);
    if (b->tex && b->tex != g->cur_tex) {
        gl->glBindTexture(GL_TEXTURE_2D, b->tex);
        g->cur_tex = b->tex;
    }
    // New storage every time, so the driver never waits for a draw that still reads the last.
    GLsizeiptr bytes = (GLsizeiptr)((size_t)units * (def->tris ? 3u : 4u) * def->stride);
    gl->glBufferData(GL_ARRAY_BUFFER, bytes, g->verts, GL_STREAM_DRAW);
    if (def->tris) gl->glDrawArrays(GL_TRIANGLES, 0, (GLsizei)(units * 3u));
    else gl->glDrawElements(GL_TRIANGLES, (GLsizei)(units * 6u), GL_UNSIGNED_SHORT, NULL);
}

// Room for one more quad (or triangle) in a batch with this state, drawing the batch before it when it
// is full or its state differs.
static uint8_t *gles2_batch(UiGles2 *g, uint32_t prog, uint32_t blend, GLuint tex, const ClipState *clip) {
    Batch *b = &g->batch;
    size_t unit = (size_t)k_progs[prog].stride * (k_progs[prog].tris ? 3u : 4u);
    uint32_t cap = (uint32_t)(VERT_BYTES / unit);
    if (cap > MAX_BATCH_QUADS) cap = MAX_BATCH_QUADS;
    if (b->units == 0u || b->units >= cap || b->prog != prog || b->blend != blend || b->tex != tex ||
        memcmp(&b->clip, clip, sizeof(*clip)) != 0) {
        gles2_flush(g);
        *b = (Batch){ .prog = prog, .blend = blend, .tex = tex, .clip = *clip };
    }
    return g->verts + unit * b->units++;
}

// Adds the pixels `px` that the clip leaves as one quad. `vert` is the program's vertex, the same at
// every corner but for its first field, the position. Corners go TL, TR, BL, BR, as the index buffer has.
static void gles2_put(UiGles2 *g, uint32_t prog, uint32_t blend, const Clip *clip, Box px, const void *vert) {
    Box b = box_and(px, clip->px);
    if (box_empty(b)) return;
    ClipState cs = gles2_clip_state(g, clip, b);
    size_t stride = k_progs[prog].stride;
    uint8_t *v = gles2_batch(g, prog, blend, 0u, &cs);
    for (int i = 0; i < 4; i++, v += stride) {
        const float pos[2] = { ((i & 1) ? b.x1 : b.x0) * g->ix, ((i & 2) ? b.y1 : b.y0) * g->iy };
        memcpy(v, vert, stride);
        memcpy(v, pos, sizeof(pos));
    }
}

// The four boxes around `hole` that make up the rest of `b`.
static void gles2_put_around(UiGles2 *g, uint32_t prog, uint32_t blend, const Clip *clip, Box b, Box hole, const void *vert) {
    gles2_put(g, prog, blend, clip, (Box){ b.x0, b.y0, b.x1, hole.y0 }, vert);
    gles2_put(g, prog, blend, clip, (Box){ b.x0, hole.y0, hole.x0, hole.y1 }, vert);
    gles2_put(g, prog, blend, clip, (Box){ hole.x1, hole.y0, b.x1, hole.y1 }, vert);
    gles2_put(g, prog, blend, clip, (Box){ b.x0, hole.y1, b.x1, b.y1 }, vert);
}

// ---- Quads ----

// A rect as the shaders take it.
typedef struct {
    Box   pt;
    float rect[4], radii[4];
    float max_rad, corner;
    // The pixels it is drawn over.
    Box   px;
} Shape;

// The pixels at least `edge` points inside the rect and clear of its corners. Every one is fully covered.
static Box gles2_inside(const UiGles2 *g, const Shape *s, float edge) {
    float mh = minf(s->rect[2], s->rect[3]);
    float dy = maxf(edge, minf(s->max_rad, mh));
    return (Box){ ceilf((s->pt.x0 + edge) * g->kx - 0.5f), ceilf((s->pt.y0 + dy) * g->ky - 0.5f),
                  floorf((s->pt.x1 - edge) * g->kx + 0.5f), floorf((s->pt.y1 - dy) * g->ky + 0.5f) };
}

static float box_area(Box b) { return box_empty(b) ? 0.0f : (b.x1 - b.x0) * (b.y1 - b.y0); }

static void gles2_put_solid(UiGles2 *g, uint32_t blend, const Clip *clip, Box px, const uint8_t rgba[4]) {
    Box b = box_and(px, clip->px);
    if (box_empty(b)) return;
    // Large opaque rects skip blending, which lets a tiled GPU drop whatever they hide.
    if (blend == BLEND_OVER && rgba[3] == 255u && box_area(b) >= SPLIT_MIN_PX) blend = BLEND_NONE;
    if (!gles2_clip_rounds(g, clip, b)) {
        ColorVert v = { 0 };
        memcpy(v.rgba, rgba, 4u);
        gles2_put(g, PROG_SOLID_RECT, blend, clip, b, &v);
        return;
    }
    // The solid program knows no clip; a sharp borderless PROG_RRECT is the same rect with one.
    RRectVert v = { .style = { 0.0f, 2.0f } };
    memcpy(v.fill, rgba, 4u);
    gles2_put(g, PROG_RRECT, blend == BLEND_NONE ? BLEND_OVER : blend, clip, b, &v);
}

// A rect's fill and border, or the hole a vibrancy quad punches.
static void gles2_put_body(UiGles2 *g, uint32_t blend, const Clip *clip, const Shape *s,
                           const uint8_t fill[4], const uint8_t ink[4], float width) {
    bool border = ink[3] != 0u;
    if (fill[3] == 0u && !border) return;
    if (s->corner > 1.5f && !border) {
        gles2_put_solid(g, blend, clip, s->px, fill);
        return;
    }
    RRectVert v = { .style = { width, s->corner } };
    memcpy(v.rect, s->rect, sizeof(v.rect));
    memcpy(v.radii, s->radii, sizeof(v.radii));
    memcpy(v.fill, fill, 4u);
    memcpy(v.ink, ink, 4u);
    Box in = gles2_inside(g, s, (border ? width : 0.0f) + g->aa);
    if (box_area(box_and(in, clip->px)) < SPLIT_MIN_PX) {
        gles2_put(g, PROG_RRECT, blend, clip, s->px, &v);
        return;
    }
    gles2_put_around(g, PROG_RRECT, blend, clip, s->px, in, &v);
    if (fill[3] != 0u) gles2_put_solid(g, blend, clip, in, fill);
}

static void gles2_draw_quad(UiGles2 *g, const QuadInst *q) {
    float r[4], border[4], shadow[4];
    memcpy(r, &q->rect, sizeof(r));
    if (!isfinite(r[0]) || !isfinite(r[1]) || !isfinite(r[2]) || !isfinite(r[3]) || !(r[2] > 0.0f && r[3] > 0.0f)) return;
    Clip clip = gles2_clip_of(g, q->flags, &q->clip);
    if (box_empty(clip.px)) return;
    f16x4_get(border, &q->border);
    f16x4_get(shadow, &q->shadow);

    Shape s = { .pt = { r[0], r[1], r[0] + r[2], r[1] + r[3] } };
    s.rect[2] = r[2] * 0.5f;
    s.rect[3] = r[3] * 0.5f;
    s.rect[0] = r[0] + s.rect[2];
    s.rect[1] = r[1] + s.rect[3];
    f16x4_get(s.radii, &q->radii);
    for (int i = 0; i < 4; i++) {
        s.radii[i] = s.radii[i] > 0.0f ? minf(s.radii[i], 65504.0f) : 0.0f;
        s.max_rad = maxf(s.max_rad, s.radii[i]);
    }
    bool sharp = !(s.max_rad > 0.01f);
    s.corner = sharp ? 2.0f : (q->flags & 1u) != 0u ? 1.0f : 0.0f;
    s.px = sharp ? px_covered(g, s.pt) : px_touched(g, box_grow(s.pt, g->aa));

    switch (q->kind) {
    case 1u: { // Vibrancy: what lies behind the window shows through.
        static const uint8_t black[4] = { 0, 0, 0, 255 }, none[4] = { 0 };
        gles2_put_body(g, BLEND_PUNCH, &clip, &s, black, none, 0.0f);
        return;
    }
    case 2u: // Glass surface.
    case 3u: { // Glass pill.
        GlassVert v = { .lit = { shadow[0], shadow[1], shadow[2] > 0.0005f ? shadow[2] : 0.0f,
                                 s.corner + (q->kind == 3u ? 4.0f : 0.0f) } };
        memcpy(v.rect, s.rect, sizeof(v.rect));
        memcpy(v.radii, s.radii, sizeof(v.radii));
        memcpy(v.rim, border, sizeof(v.rim));
        gles2_linear_ink(v.fill, &q->fill);
        gles2_linear_ink(v.ink, &q->second_ink);
        if (!(v.rim[2] > 0.0005f)) v.rim[2] = 0.0f;
        bool ring = v.ink[3] > 0.0005f;
        if (!ring) memset(v.ink, 0, sizeof(v.ink));
        if (!ring || (q->flags & 16u) != 0u || !(v.rim[3] > 0.0005f)) v.rim[3] = 0.0f;
        gles2_put(g, PROG_GLASS, BLEND_OVER, &clip, s.px, &v);
        return;
    }
    case 4u: { // Radial glow.
        float sigma = shadow[0] > 0.01f ? shadow[0] : 0.45f;
        float k = 0.5f / (sigma * sigma), edge = expf(-k);
        GlowVert v = { .fall = { k, edge, 1.0f / maxf(1.0f - edge, 1e-5f) } };
        memcpy(v.rect, s.rect, sizeof(v.rect));
        gles2_linear_ink(v.fill, &q->fill);
        gles2_put(g, PROG_GLOW, BLEND_OVER, &clip, px_touched(g, s.pt), &v);
        return;
    }
    case 5u: { // Two-stop gradient.
        bool rim = border[0] > 0.01f && shadow[1] > 0.001f;
        GradientVert v = { .style = { shadow[0] > 0.5f ? 1.0f : 0.0f, rim ? border[0] : 0.0f,
                                      rim ? clamp01(shadow[1]) : 0.0f, s.corner } };
        memcpy(v.rect, s.rect, sizeof(v.rect));
        memcpy(v.radii, s.radii, sizeof(v.radii));
        gles2_linear_ink(v.from, &q->fill);
        gles2_linear_ink(v.to, &q->second_ink);
        gles2_put(g, PROG_GRADIENT, BLEND_OVER, &clip, s.px, &v);
        return;
    }
    default:
        break;
    }

    if (q->kind == 0u && shadow[0] > 0.01f && shadow[3] > 0.001f && isfinite(shadow[0]) && isfinite(shadow[1])) {
        ShadowVert v = { .shadow = { shadow[0], shadow[1], clamp01(shadow[3]), s.corner } };
        memcpy(v.rect, s.rect, sizeof(v.rect));
        memcpy(v.radii, s.radii, sizeof(v.radii));
        Box reach = px_touched(g, box_grow(s.pt, shadow[0] * 2.4f + fabsf(shadow[1]) + 2.0f));
        // Under the body the shadow is masked out. A sharp body is exactly the pixels left out here;
        // a round one keeps its edge, which the shader masks.
        Box hole = sharp ? s.px : gles2_inside(g, &s, g->aa);
        if (box_empty(hole)) gles2_put(g, PROG_SHADOW, BLEND_OVER, &clip, reach, &v);
        else gles2_put_around(g, PROG_SHADOW, BLEND_OVER, &clip, reach, hole, &v);
    }
    uint8_t fill[4], ink[4] = { 0 };
    gles2_ink(g, &q->fill, fill);
    if (border[0] > 0.01f) gles2_ink(g, &q->second_ink, ink);
    gles2_put_body(g, BLEND_OVER, &clip, &s, fill, ink, border[0]);
}

// ---- Triangles ----

static void gles2_draw_tri(UiGles2 *g, const TriInst *t) {
    float p[3][2];
    memcpy(p[0], &t->a, sizeof(p[0]));
    memcpy(p[1], &t->b, sizeof(p[1]));
    memcpy(p[2], &t->c, sizeof(p[2]));
    Box pt = { p[0][0], p[0][1], p[0][0], p[0][1] };
    for (int i = 0; i < 3; i++) {
        if (!isfinite(p[i][0]) || !isfinite(p[i][1])) return;
        pt = (Box){ minf(pt.x0, p[i][0]), minf(pt.y0, p[i][1]), maxf(pt.x1, p[i][0]), maxf(pt.y1, p[i][1]) };
    }
    uint32_t slot = t->meta[0];
    Clip clip = slot == UI_NO_CLIP ? (Clip){ .px = px_target(g) } : gles2_clip_slot(g, slot, 0.0f);
    Box whole = box_and(px_touched(g, pt), px_target(g)), b = box_and(whole, clip.px);
    if (box_empty(b)) return;
    ClipState cs = gles2_clip_state(g, &clip, b);
    // A triangle is not cut to its clip here, so a rectangular one is left to the scissor.
    if (cs.mode == 0.0f && memcmp(&whole, &b, sizeof(b)) != 0) {
        cs.mode = 1.0f;
        cs.px = clip.px;
        cs.pt = clip.pt;
    }
    ColorVert v[3];
    const void *ink[3] = { &t->ink_a, &t->ink_b, &t->ink_c };
    for (int i = 0; i < 3; i++) {
        memcpy(v[i].pos, p[i], sizeof(v[i].pos));
        gles2_ink(g, ink[i], v[i].rgba);
    }
    memcpy(gles2_batch(g, PROG_TRI, BLEND_OVER, 0u, &cs), v, sizeof(v));
}

// ---- Images and glyphs ----

// The part [t0, t1] of the span [a0, a1].
static void span_cut(float out[2], float a0, float a1, float t0, float t1) {
    out[0] = a0 + (a1 - a0) * t0;
    out[1] = a0 + (a1 - a0) * t1;
}

// Adds a textured quad over `q`, in pixels, cut to its clip with its texture coordinates `uv`. With
// `cell`, it is a glyph between pixels: `cell` spans the glyph's texels and frac_size is its fraction
// of a pixel, then its size.
static void gles2_put_textured(UiGles2 *g, uint32_t prog, GLuint tex, const Clip *clip, Box q, Box uv,
                               const uint8_t rgba[4], const float cell[2], const float frac_size[4]) {
    Box b = box_and(q, clip->px);
    if (box_empty(b)) return;
    ClipState cs = gles2_clip_state(g, clip, b);
    float tx0 = (b.x0 - q.x0) / (q.x1 - q.x0), tx1 = b.x1 == q.x1 ? 1.0f : (b.x1 - q.x0) / (q.x1 - q.x0);
    float ty0 = (b.y0 - q.y0) / (q.y1 - q.y0), ty1 = b.y1 == q.y1 ? 1.0f : (b.y1 - q.y0) / (q.y1 - q.y0);
    float u[2], v[2], cx[2] = { 0 }, cy[2] = { 0 };
    span_cut(u, uv.x0, uv.x1, tx0, tx1);
    span_cut(v, uv.y0, uv.y1, ty0, ty1);
    if (cell) {
        span_cut(cx, 0.0f, cell[0], tx0, tx1);
        span_cut(cy, 0.0f, cell[1], ty0, ty1);
    }
    uint8_t *out = gles2_batch(g, prog, BLEND_OVER, tex, &cs);
    for (int i = 0; i < 4; i++) {
        int right = i & 1, low = i >> 1;
        float x = (right ? b.x1 : b.x0) * g->ix, y = (low ? b.y1 : b.y0) * g->iy;
        if (cell) {
            ShiftVert vert = { .pos = { x, y }, .uv = { u[right], v[low] }, .cell = { cx[right], cy[low] },
                               .frac = { frac_size[0], frac_size[1] }, .size = { frac_size[2], frac_size[3] } };
            memcpy(vert.rgba, rgba, 4u);
            memcpy(out, &vert, sizeof(vert));
            out += sizeof(vert);
        } else {
            TexVert vert = { .pos = { x, y }, .uv = { u[right], v[low] } };
            memcpy(vert.rgba, rgba, 4u);
            memcpy(out, &vert, sizeof(vert));
            out += sizeof(vert);
        }
    }
}

// External slots are disjoint from persistent still images, including auto allocation.
static uint32_t gles2_image_index(uint32_t id) {
    uint32_t slot = id & ~UI_IMAGE_EXTERNAL;
    if ((id & UI_IMAGE_EXTERNAL) && slot && slot <= UI_MAX_EXTERNAL) return MAX_IMAGES + slot - 1u;
    return id && id <= MAX_IMAGES ? id - 1u : UINT32_MAX;
}

// An image that is not uploaded draws nothing.
static void gles2_draw_image(UiGles2 *g, const ImageInst *m) {
    uint32_t slot = gles2_image_index(m->image);
    if (slot == UINT32_MAX || !g->images[slot]) return;
    float r[4], t[4];
    memcpy(r, &m->rect, sizeof(r));
    memcpy(t, &m->uv, sizeof(t));
    for (int i = 0; i < 4; i++) if (!isfinite(r[i]) || !isfinite(t[i])) return;
    Box pt = { r[0], r[1], r[0] + r[2], r[1] + r[3] }, uv = { t[0], t[1], t[2], t[3] };
    // A negative size mirrors the image.
    if (r[2] < 0.0f) { pt.x0 = r[0] + r[2]; pt.x1 = r[0]; uv.x0 = t[2]; uv.x1 = t[0]; }
    if (r[3] < 0.0f) { pt.y0 = r[1] + r[3]; pt.y1 = r[1]; uv.y0 = t[3]; uv.y1 = t[1]; }
    if (box_empty(pt)) return;
    Clip clip = gles2_clip_of(g, m->flags, &m->clip);
    uint8_t tint[4];
    gles2_ink(g, &m->tint, tint);
    if (tint[3] == 0u) return;
    // The geometry ends on whole pixels and the coordinates follow it there, so each pixel's centre
    // samples what it would on the exact rect.
    Box q = px_covered(g, pt);
    float ux = (uv.x1 - uv.x0) / (pt.x1 - pt.x0), uy = (uv.y1 - uv.y0) / (pt.y1 - pt.y0);
    uv = (Box){ uv.x0 + (q.x0 * g->ix - pt.x0) * ux, uv.y0 + (q.y0 * g->iy - pt.y0) * uy,
                uv.x0 + (q.x1 * g->ix - pt.x0) * ux, uv.y0 + (q.y1 * g->iy - pt.y0) * uy };
    gles2_put_textured(g, PROG_IMAGE, g->images[slot], &clip, q, uv, tint, NULL, NULL);
}

static void gles2_draw_glyphs(UiGles2 *g, uint32_t first, uint32_t count) {
    // Glyph positions are pixels at `scale`. A target that rounds to a different size is a hair off it.
    float sx = g->kx / g->scale, sy = g->ky / g->scale;
    if (fabsf(sx - 1.0f) < 1e-6f) sx = 1.0f;
    if (fabsf(sy - 1.0f) < 1e-6f) sy = 1.0f;
    Clip clip = { 0 };
    for (uint32_t i = first; i < first + count; i++) {
        const GlyphInst *gi = &g->glyphs[i];
        // A run's glyphs share a clip: the slot, the feather in 64ths of a point and the backdrop the wgpu
        // renderer's coverage transfer asks for, which is unused here.
        if (i == first || gi->clip_ix != gi[-1].clip_ix) {
            uint32_t feather = (gi->clip_ix >> 16u) & 0x3FFFu;
            clip = gles2_clip_slot(g, gi->clip_ix & 0xFFFFu, feather ? 64.0f / (float)feather : 0.0f);
        }
        float pos[2], size[2], uv0[2], uvs[2];
        uint8_t rgba[4];
        memcpy(pos, &gi->pos, sizeof(pos));
        f16x2_get(size, &gi->size);
        f16x2_get(uv0, &gi->uv_pos);
        f16x2_get(uvs, &gi->uv_size);
        gles2_ink(g, &gi->color, rgba);
        if (box_empty(clip.px) || rgba[3] == 0u || !isfinite(pos[0]) || !isfinite(pos[1]) ||
            !(size[0] > 0.0f && size[1] > 0.0f && size[0] <= 65504.0f && size[1] <= 65504.0f)) continue;
        float x = pos[0] * sx, y = pos[1] * sy;
        if (pos[0] == floorf(pos[0]) && pos[1] == floorf(pos[1])) {
            // At rest: whole pixels, so one texel each.
            x = roundf(x);
            y = roundf(y);
            Box q = { x, y, x + size[0], y + size[1] }, uv = { uv0[0], uv0[1], uv0[0] + uvs[0], uv0[1] + uvs[1] };
            gles2_put_textured(g, PROG_GLYPH_REST, g->atlas_tex, &clip, q, uv, rgba, NULL, NULL);
            continue;
        }
        // In motion: the quad stays on the pixel grid, a pixel larger, and the shader moves the coverage
        // inside it.
        float x0 = floorf(x), y0 = floorf(y);
        float frac_size[4] = { x - x0, y - y0, size[0], size[1] };
        float cell[2] = { size[0] + ceilf(frac_size[0]), size[1] + ceilf(frac_size[1]) };
        Box q = { x0, y0, x0 + cell[0], y0 + cell[1] };
        Box uv = { uv0[0], uv0[1],
                   uv0[0] + uvs[0] + ceilf(frac_size[0]) * uvs[0] / maxf(size[0], 1.0f),
                   uv0[1] + uvs[1] + ceilf(frac_size[1]) * uvs[1] / maxf(size[1], 1.0f) };
        gles2_put_textured(g, PROG_GLYPH_SHIFT, g->atlas_tex, &clip, q, uv, rgba, cell, frac_size);
    }
}

// ---- Strokes ----

// Points along a curve that stand in for it when its pixels are found.
#define STROKE_SAMPLES 17

// Covers every pixel within `pad` points of the polyline with boxes that do not overlap. A long diagonal
// curve is cut into strips across its longer axis: its bounding box is mostly empty, and stroke
// fragments are the dearest there are.
static void gles2_put_stroke(UiGles2 *g, uint32_t prog, const Clip *clip, float (*pts)[2], int n, float pad, const void *vert) {
    float lo[2] = { INFINITY, INFINITY }, hi[2] = { -INFINITY, -INFINITY };
    for (int i = 0; i < n; i++) {
        pts[i][0] *= g->kx;
        pts[i][1] *= g->ky;
        for (int k = 0; k < 2; k++) {
            lo[k] = minf(lo[k], pts[i][k]);
            hi[k] = maxf(hi[k], pts[i][k]);
        }
    }
    pad *= maxf(g->kx, g->ky);
    int ax = hi[0] - lo[0] >= hi[1] - lo[1] ? 0 : 1, cross = 1 - ax;
    float from = floorf(lo[ax] - pad), to = ceilf(hi[ax] + pad), strips = 1.0f;
    if (hi[cross] - lo[cross] > 32.0f + 2.0f * pad) strips = minf(16.0f, ceilf((to - from) / 32.0f));
    float step = ceilf((to - from) / strips);
    for (float s0 = from; s0 < to; s0 += step) {
        float s1 = minf(s0 + step, to), m0 = INFINITY, m1 = -INFINITY;
        for (int i = 0; i + 1 < n; i++) {
            const float *p = pts[i], *q = pts[i + 1];
            float du = q[ax] - p[ax], t0 = 0.0f, t1 = 1.0f;
            // The part of this segment that can reach the strip.
            if (fabsf(du) > 0.001f) {
                float a = (s0 - pad - p[ax]) / du, b = (s1 + pad - p[ax]) / du;
                t0 = maxf(t0, minf(a, b));
                t1 = minf(t1, maxf(a, b));
            } else if (p[ax] < s0 - pad - 0.001f || p[ax] > s1 + pad + 0.001f) {
                continue;
            }
            if (t0 > t1) continue;
            float dv = q[cross] - p[cross], a = p[cross] + dv * t0, b = p[cross] + dv * t1;
            m0 = minf(m0, minf(a, b));
            m1 = maxf(m1, maxf(a, b));
        }
        if (m0 <= m1) {
            m0 = floorf(m0 - pad);
            m1 = ceilf(m1 + pad);
            gles2_put(g, prog, BLEND_OVER, clip, ax == 0 ? (Box){ s0, m0, s1, m1 } : (Box){ m0, s0, m1, s1 }, vert);
        }
        // Past 2^24 a float step can vanish.
        if (!(s0 + step > s0)) break;
    }
}

// Twice the integral of sqrt(x^2 + 1), which a parabola's arc length comes down to.
static double arc_int(double x) {
    double r = sqrt(x * x + 1.0);
    return x * r + copysign(log(fabs(x) + r), x);
}

// A quadratic Bezier's share of its length up to t, k * arc_int(x0 + dx t) + c: bezier_arc_len in
// shaders.wgsl.inc over the curve's whole length.
typedef struct { double x0, dx, m, k, c; } BezierLen;

static BezierLen bezier_len(const float a[2], const float b[2]) {
    double aa = (double)a[0] * a[0] + (double)a[1] * a[1], bb = (double)b[0] * b[0] + (double)b[1] * b[1];
    double ab = (double)a[0] * b[0] + (double)a[1] * b[1];
    // How near the parabola passes to a standstill. The floor keeps the shader's floats exact enough where
    // the curve doubles back on itself.
    double d2 = fmax(aa - ab * ab / bb, 1e-6 * fmax(aa, bb));
    BezierLen l = { .m = 1.0 / sqrt(bb * d2) };
    l.x0 = ab * l.m;
    l.dx = bb * l.m;
    l.k = 1.0 / (arc_int(l.x0 + l.dx) - arc_int(l.x0));
    l.c = -l.k * arc_int(l.x0);
    return l;
}

// The t at which that share is s: Newton's method, bisecting whenever it leaves the bracket.
static float bezier_t_for_s(const BezierLen *l, float s) {
    if (s <= 0.0f || s >= 1.0f) return clamp01(s);
    double lo = 0.0, hi = 1.0, t = s;
    for (int i = 0; i < 24; i++) {
        double x = l->x0 + l->dx * t, err = l->k * arc_int(x) + l->c - (double)s;
        if (fabs(err) <= 1e-7) break;
        if (err < 0.0) lo = t;
        else hi = t;
        double next = t - err / (2.0 * l->k * l->dx * sqrt(x * x + 1.0));
        t = next > lo && next < hi ? next : 0.5 * (lo + hi);
    }
    return (float)t;
}

static void gles2_draw_stroke(UiGles2 *g, const StrokeInst *s) {
    float c[4], e[4], arc[4];
    memcpy(c, &s->ctrl, sizeof(c));
    memcpy(e, &s->end_w, sizeof(e));
    f16x4_get(arc, &s->arc);
    for (int i = 0; i < 4; i++) if (!isfinite(c[i]) || !isfinite(e[i]) || !isfinite(arc[i])) return;
    uint32_t slot = s->meta[0], flags = s->meta[2];
    uint8_t rgba[4];
    gles2_ink(g, &s->ink, rgba);
    float hw = e[2], len = e[3], s0 = arc[0], s1 = arc[1], feather = arc[2], period = arc[3];
    bool round_cap = (flags & 1u) != 0u, dashed = (flags & 16u) != 0u && period > 0.01f;
    // The window along the stroke that shows. An empty one still shows as a dot with round caps.
    float lo = maxf(s0, 0.0f), hi = minf(s1, 1.0f);
    if (rgba[3] == 0u || !(hw >= 0.0f) || !(lo <= hi) || (!round_cap && lo == hi)) return;
    Clip clip = slot == UI_NO_CLIP ? (Clip){ .px = px_target(g) } : gles2_clip_slot(g, slot, 0.0f);
    if (box_empty(clip.px)) return;
    // Without a feather the ramp starts a whole length early; without dashes they never advance.
    float fx[4] = { 1.0f, -1.0f, dashed ? len / period : 0.0f, dashed ? clamp01((float)s->meta[1] / 255.0f) : 1.0f };
    if (feather > 0.01f) {
        fx[0] = maxf(len * g->scale, 0.001f) / feather;
        fx[1] = s0;
    }
    // Coverage ramps over three quarters of a pixel, half of it outside the edge.
    float pad = hw + 0.75f / maxf(g->scale, 1.0f);
    float pts[STROKE_SAMPLES][2];

    if (s->meta[3] == 2u) {
        float r = e[0], sweep = c[3] - c[2];
        ArcVert v = { .arc = { c[0], c[1], r, hw }, .ang = { c[2], sweep == 0.0f ? 0.0f : 1.0f / sweep, lo, hi },
                      .ends = { c[0] + r * cosf(c[2] + sweep * lo), c[1] + r * sinf(c[2] + sweep * lo),
                                c[0] + r * cosf(c[2] + sweep * hi), c[1] + r * sinf(c[2] + sweep * hi) },
                      .fx = { fx[0], fx[1], fx[2], fx[3] + (round_cap ? 0.0f : 2.0f) } };
        // A whole circle has no ends, and rounding must not cut a notch where it closes.
        if (fabsf(sweep) >= TWO_PI - 1e-3f && lo <= 0.0f && hi >= 1.0f) {
            v.ang[2] = -1.0f;
            v.ang[3] = 2.0f;
        }
        memcpy(v.rgba, rgba, 4u);
        // No sweep at all is a whole ring, as in shaders.wgsl.inc.
        float a0 = sweep == 0.0f ? 0.0f : c[2] + sweep * lo;
        float span = sweep == 0.0f ? TWO_PI : sweep * (hi - lo);
        if (fabsf(span) > TWO_PI) span = TWO_PI;
        float turn = span / (float)(STROKE_SAMPLES - 1);
        for (int i = 0; i < STROKE_SAMPLES; i++) {
            pts[i][0] = c[0] + r * cosf(a0 + turn * (float)i);
            pts[i][1] = c[1] + r * sinf(a0 + turn * (float)i);
        }
        // The arc bulges past the chords between the samples.
        pad += fabsf(r) * (1.0f - cosf(turn * 0.5f));
        gles2_put_stroke(g, PROG_STROKE_ARC, &clip, pts, STROKE_SAMPLES, pad, &v);
        return;
    }

    // p0 + 2at + bt^2, from p0 to p0 + chord.
    float a[2] = { c[2] - c[0], c[3] - c[1] }, b[2] = { c[0] - 2.0f * c[2] + e[0], c[1] - 2.0f * c[3] + e[1] };
    float chord[2] = { e[0] - c[0], e[1] - c[1] };
    float len2 = chord[0] * chord[0] + chord[1] * chord[1];
    float off = fabsf(a[0] * chord[1] - a[1] * chord[0]), at = a[0] * chord[0] + a[1] * chord[1];
    bool dot = len2 < 1e-8f && a[0] * a[0] + a[1] * a[1] < 1e-8f;
    // Straight when the control point is within a hundredth of a point of the chord, between its ends.
    if (dot || (len2 >= 1e-8f && off * off <= 1e-4f * len2 && at >= 0.0f && at <= len2)) {
        LineVert v = { .seg = { c[0], c[1], chord[0], chord[1] }, .win = { hw, lo, hi, 1.0f / maxf(len2, 1e-8f) },
                       .fx = { fx[0], fx[1], fx[2], fx[3] } };
        if (!round_cap) v.win[3] = -v.win[3];
        // A point has no direction to be cut along: a disc whatever its caps.
        if (dot) v = (LineVert){ .seg = { c[0], c[1] }, .win = { hw, 0.0f, 1.0f, 0.0f }, .fx = { fx[0], fx[1], fx[2], fx[3] } };
        memcpy(v.rgba, rgba, 4u);
        for (int i = 0; i < 2; i++) {
            float t = i == 0 ? lo : hi;
            pts[i][0] = c[0] + chord[0] * t;
            pts[i][1] = c[1] + chord[1] * t;
        }
        gles2_put_stroke(g, PROG_STROKE_LINE, &clip, pts, 2, pad, &v);
        return;
    }

    BezierVert v = { .a = { c[0], c[1], a[0], a[1] }, .b = { b[0], b[1] }, .c = { 0.0f, 0.0f, hw },
                     .fx = { fx[0], fx[1], fx[2], fx[3] + (round_cap ? 0.0f : 2.0f) } };
    memcpy(v.rgba, rgba, 4u);
    float bb = b[0] * b[0] + b[1] * b[1], aa = a[0] * a[0] + a[1] * a[1], t0 = lo, t1 = hi;
    // A curve this close to even speed is measured by t, as in shaders.wgsl.inc.
    if (bb > 1e-4f * aa && (lo > 0.0f || hi < 1.0f || feather > 0.01f || dashed)) {
        BezierLen l = bezier_len(a, b);
        t0 = bezier_t_for_s(&l, lo);
        t1 = bezier_t_for_s(&l, hi);
        v.win[2] = (float)l.m;
        v.win[3] = (float)l.c;
        v.c[3] = (float)l.k;
    }
    // An end the window leaves open is put out of reach, so rounding cannot cut the last pixels off.
    v.win[0] = lo > 0.0f ? t0 : -1.0f;
    v.win[1] = hi < 1.0f ? t1 : 2.0f;
    float dt = (t1 - t0) / (float)(STROKE_SAMPLES - 1);
    for (int i = 0; i < STROKE_SAMPLES; i++) {
        float t = i == STROKE_SAMPLES - 1 ? t1 : t0 + dt * (float)i;
        pts[i][0] = c[0] + t * (2.0f * a[0] + t * b[0]);
        pts[i][1] = c[1] + t * (2.0f * a[1] + t * b[1]);
    }
    memcpy(&v.b[2], pts[0], sizeof(pts[0]));
    memcpy(v.c, pts[STROKE_SAMPLES - 1], sizeof(pts[0]));
    // The curve bulges past the chords between the samples by at most a quarter of |b| dt^2.
    pad += 0.25f * sqrtf(bb) * dt * dt;
    gles2_put_stroke(g, PROG_STROKE_BEZIER, &clip, pts, STROKE_SAMPLES, pad, &v);
}

// ---- Contexts, surfaces and textures ----

static bool gles2_make_current(UiGles2 *g) {
    const EglLib *egl = g->egl;
    if (g->lost || !g->egl_ctx) return false;
    // Another window's context may be current: ask, never assume.
    if (egl->eglGetCurrentContext() == g->egl_ctx && egl->eglGetCurrentSurface(EGL_DRAW) == g->egl_surf &&
        egl->eglGetCurrentSurface(EGL_READ) == g->egl_surf) return true;
    if (g->egl_surf == EGL_NO_SURFACE && !g->has_surfaceless) return false;
    if (egl->eglMakeCurrent(g->dpy, g->egl_surf, g->egl_surf, g->egl_ctx)) return true;
    EGLint err = egl->eglGetError();
    if (err == EGL_CONTEXT_LOST) g->lost = true;
    if (err == EGL_BAD_SURFACE || err == EGL_BAD_NATIVE_WINDOW) g->surf_retired = true;
    return false;
}

// GL errors since the last call, forgotten. Bounded: a lost context reports them forever.
static GLenum gles2_take_error(const UiGles2 *g) {
    GLenum first = GL_NO_ERROR;
    for (int i = 0; i < 16; i++) {
        GLenum err = g->gl->glGetError();
        if (err == GL_NO_ERROR) break;
        if (first == GL_NO_ERROR) first = err;
    }
    return first;
}

// The window in pixels, as large as the GPU can make it.
static void gles2_window_px(const UiGles2 *g, uint32_t *w, uint32_t *h) {
    float fw = roundf((float)g->width_pt * g->scale), fh = roundf((float)g->height_pt * g->scale);
    float max = (float)g->max_dim;
    *w = !(fw >= 1.0f) ? 1u : (uint32_t)minf(fw, max);
    *h = !(fh >= 1.0f) ? 1u : (uint32_t)minf(fh, max);
}

// Destroys the window's EGLSurface and its buffers. The context and everything in it stay.
static void gles2_close_surface(UiGles2 *g) {
    const EglLib *egl = g->egl;
    if (g->egl_ctx && egl->eglGetCurrentContext() == g->egl_ctx)
        (void)egl->eglMakeCurrent(g->dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    if (g->egl_surf != EGL_NO_SURFACE) (void)egl->eglDestroySurface(g->dpy, g->egl_surf);
    g->egl_surf = EGL_NO_SURFACE;
    if (g->wl_win) g_wl.wl_egl_window_destroy(g->wl_win);
    g->wl_win = NULL;
}

// Makes the surface this context draws to, and makes both current.
static bool gles2_open_surface(UiGles2 *g) {
    const EglLib *egl = g->egl;
    if (g->headless) {
        // Frames go to a framebuffer object. A context that cannot do without a surface gets a 1x1 one.
        if (g->has_surfaceless && gles2_make_current(g)) return true;
        static const EGLint one[] = { EGL_WIDTH, 1, EGL_HEIGHT, 1, EGL_NONE };
        g->egl_surf = egl->eglCreatePbufferSurface(g->dpy, g->cfg, one);
        if (g->egl_surf != EGL_NO_SURFACE && gles2_make_current(g)) return true;
        gles2_close_surface(g);
        return false;
    }
    uint32_t w, h;
    gles2_window_px(g, &w, &h);
    EGLNativeWindowType win = (EGLNativeWindowType)g->xcb_window;
    if (g->kind == UI_SURFACE_WAYLAND) {
        g->wl_win = g_wl.wl_egl_window_create(g->wl_surface, (int)w, (int)h);
        if (!g->wl_win) return false;
        win = (EGLNativeWindowType)g->wl_win;
    }
    // On X11, EGL has its own connection, and the server may not have made the window yet.
    int tries = g->kind == UI_SURFACE_XCB ? 20 : 1;
    for (int i = 0; i < tries && g->egl_surf == EGL_NO_SURFACE; i++) {
        if (i > 0) nanosleep(&(struct timespec){ .tv_nsec = 2000000L }, NULL);
        g->egl_surf = egl->eglCreateWindowSurface(g->dpy, g->cfg, win, NULL);
    }
    if (g->egl_surf == EGL_NO_SURFACE || !gles2_make_current(g)) {
        gles2_close_surface(g);
        return false;
    }
    // The shell paces frames by the compositor's callbacks; EGL must not wait for them as well. This
    // belongs to the surface, so each new one is told.
    (void)egl->eglSwapInterval(g->dpy, 0);
    g->win_w = w;
    g->win_h = h;
    g->surf_retired = false;
    return true;
}

// The config closest to 8-bit colour with exactly this alpha and no depth, stencil or samples.
// eglChooseConfig takes sizes as minimums and lists deeper colours first, so its first is not it.
static EGLConfig gles2_choose_config(const UiGles2 *g, EGLint surface_bits, EGLint alpha, EGLint *got_alpha) {
    const EglLib *egl = g->egl;
    const EGLint attrs[] = {
        EGL_SURFACE_TYPE, surface_bits, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
        EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, alpha,
        EGL_DEPTH_SIZE, 0, EGL_STENCIL_SIZE, 0, EGL_NONE,
    };
    EGLConfig cfgs[128], best = NULL;
    EGLint n = 0, best_cost = 64;
    if (!egl->eglChooseConfig(g->dpy, attrs, cfgs, 128, &n)) return NULL;
    for (EGLint i = 0; i < n && i < 128; i++) {
        static const EGLint names[7] = {
            EGL_ALPHA_SIZE, EGL_RED_SIZE, EGL_GREEN_SIZE, EGL_BLUE_SIZE, EGL_DEPTH_SIZE, EGL_STENCIL_SIZE, EGL_SAMPLES,
        };
        EGLint v[7] = { 0 };
        for (int k = 0; k < 7; k++) (void)egl->eglGetConfigAttrib(g->dpy, cfgs[i], names[k], &v[k]);
        EGLint cost = (v[0] != alpha ? 16 : 0) + (v[1] != 8 || v[2] != 8 || v[3] != 8 ? 8 : 0)
                    + (v[4] ? 4 : 0) + (v[5] ? 2 : 0) + (v[6] ? 1 : 0);
        if (cost < best_cost) {
            best_cost = cost;
            best = cfgs[i];
            *got_alpha = v[0];
        }
    }
    return best;
}

// Makes a context and its surface on one display, sharing textures with `share` if given.
static bool gles2_open_on(UiGles2 *g, EGLDisplay dpy, EGLContext share) {
    const EglLib *egl = g->egl;
    EGLint major = 0, minor = 0;
    if (!egl->eglInitialize(dpy, &major, &minor) || !egl->eglBindAPI(EGL_OPENGL_ES_API)) return false;
    g->dpy = dpy;
    const char *ext = egl->eglQueryString(dpy, EGL_EXTENSIONS);
    g->has_surfaceless = gles2_has_ext(ext, "EGL_KHR_surfaceless_context");
    g->has_damage = egl->eglSwapBuffersWithDamageKHR &&
        (gles2_has_ext(ext, "EGL_KHR_swap_buffers_with_damage") || gles2_has_ext(ext, "EGL_EXT_swap_buffers_with_damage"));
    // An opaque window asks for no alpha. Where only alpha configs fit its visual it takes one, and the
    // frame keeps that alpha at 1. A transparent window takes nothing less than alpha.
    EGLint want = g->headless || g->transparent ? 8 : 0;
    for (int i = 0; i < (g->transparent ? 1 : 2); i++) {
        EGLint alpha = i == 0 ? want : 8 - want, got = 0;
        EGLConfig cfg = gles2_choose_config(g, g->headless ? EGL_PBUFFER_BIT : EGL_WINDOW_BIT, alpha, &got);
        // Without a surface to match, any config will do.
        if (!cfg && g->headless && g->has_surfaceless) cfg = gles2_choose_config(g, 0, alpha, &got);
        if (!cfg || (g->transparent && got < 8)) continue;
        static const EGLint attrs[] = { EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE };
        g->cfg = cfg;
        g->egl_ctx = egl->eglCreateContext(dpy, cfg, share, attrs);
        if (!g->egl_ctx) continue;
        if (gles2_open_surface(g)) return true;
        (void)egl->eglDestroyContext(dpy, g->egl_ctx);
        g->egl_ctx = EGL_NO_CONTEXT;
    }
    return false;
}

static bool gles2_open(UiGles2 *g, EGLContext share) {
    const EglLib *egl = g->egl;
    // surf->display on X11 is an xcb_connection_t, which EGL_PLATFORM_X11 would read as a Display. A
    // window's id is good on any connection, so EGL opens its own to the default display.
    EGLenum platform = g->headless ? EGL_PLATFORM_SURFACELESS_MESA
                     : g->kind == UI_SURFACE_WAYLAND ? EGL_PLATFORM_WAYLAND_KHR : EGL_PLATFORM_X11_KHR;
    void *native = g->kind == UI_SURFACE_WAYLAND ? g->wl_display : EGL_DEFAULT_DISPLAY;
    for (int i = 0; i < 2; i++) {
        EGLDisplay dpy = EGL_NO_DISPLAY;
        if (i == 1) dpy = egl->eglGetDisplay(native);
        else if (egl->eglGetPlatformDisplayEXT) dpy = egl->eglGetPlatformDisplayEXT(platform, native, NULL);
        if (dpy != EGL_NO_DISPLAY && gles2_open_on(g, dpy, share)) return true;
    }
    return false;
}

static GLuint gles2_make_texture(const UiGles2 *g, GLint filter) {
    const GlLib *gl = g->gl;
    GLuint tex = 0u;
    gl->glGenTextures(1, &tex);
    if (!tex) return 0u;
    gl->glActiveTexture(GL_TEXTURE0);
    gl->glBindTexture(GL_TEXTURE_2D, tex);
    // GLES2 samples a size that is no power of two only when clamped and without mipmaps.
    gl->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filter);
    gl->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filter);
    gl->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    gl->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    return tex;
}

// What every new context starts with: its limits, the index buffer, the vertex buffer and the atlas.
// Programs are built when they first draw.
static bool gles2_init_context(UiGles2 *g) {
    const GlLib *gl = g->gl;
    const char *ext = (const char *)gl->glGetString(GL_EXTENSIONS);
    GLint max_tex = 0, max_view[2] = { 0 }, max_attribs = 0;
    gl->glGetIntegerv(GL_MAX_TEXTURE_SIZE, &max_tex);
    gl->glGetIntegerv(GL_MAX_VIEWPORT_DIMS, max_view);
    gl->glGetIntegerv(GL_MAX_VERTEX_ATTRIBS, &max_attribs);
    if (max_view[0] > 0 && max_view[0] < max_tex) max_tex = max_view[0];
    if (max_view[1] > 0 && max_view[1] < max_tex) max_tex = max_view[1];
    if (max_tex < (GLint)UI_ATLAS_DIM || max_attribs < (GLint)MAX_ATTRIBS) {
        fprintf(stderr, "ui gles2: the GPU's limits are too small (textures of %d, %d vertex attributes)\n", max_tex, max_attribs);
        return false;
    }
    g->max_dim = (uint32_t)max_tex < UI_MAX_IMAGE_DIM ? (uint32_t)max_tex : UI_MAX_IMAGE_DIM;
    g->atlas_fmt = gles2_has_ext(ext, "GL_EXT_texture_rg") || gles2_has_ext(ext, "GL_ARB_texture_rg") ? GL_RED_EXT : GL_ALPHA;
    g->has_discard = gl->glDiscardFramebufferEXT && gles2_has_ext(ext, "GL_EXT_discard_framebuffer");
    (void)gles2_take_error(g);

    size_t ix_bytes = (size_t)MAX_BATCH_QUADS * 6u * sizeof(uint16_t);
    uint16_t *ix = malloc(ix_bytes);
    if (!ix) return false;
    for (uint32_t q = 0; q < MAX_BATCH_QUADS; q++) {
        static const uint8_t corner[6] = { 0, 1, 2, 2, 1, 3 };
        for (uint32_t k = 0; k < 6u; k++) ix[q * 6u + k] = (uint16_t)(q * 4u + corner[k]);
    }
    gl->glGenBuffers(1, &g->vbo);
    gl->glGenBuffers(1, &g->ebo);
    gl->glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, g->ebo);
    gl->glBufferData(GL_ELEMENT_ARRAY_BUFFER, (GLsizeiptr)ix_bytes, ix, GL_STATIC_DRAW);
    free(ix);
    // Each glyph pixel is one texel, so the atlas is never filtered.
    g->atlas_tex = gles2_make_texture(g, GL_NEAREST);
    gl->glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    gl->glTexImage2D(GL_TEXTURE_2D, 0, (GLint)g->atlas_fmt, UI_ATLAS_DIM, UI_ATLAS_DIM, 0, g->atlas_fmt, GL_UNSIGNED_BYTE, NULL);
    g->atlas_stale = true;
    GLenum err = gles2_take_error(g);
    if (err != GL_NO_ERROR || !g->vbo || !g->ebo || !g->atlas_tex) {
        fprintf(stderr, "ui gles2: no memory for the buffers and the glyph atlas (0x%x)\n", err);
        return false;
    }
    return true;
}

static void gles2_drop_target(UiGles2 *g) {
    if (g->fbo) g->gl->glDeleteFramebuffers(1, &g->fbo);
    if (g->fbo_tex) g->gl->glDeleteTextures(1, &g->fbo_tex);
    g->fbo = g->fbo_tex = 0u;
}

// Deletes what gles2_init_context and the programs made. The context must be current. Images stay.
static void gles2_drop_objects(UiGles2 *g) {
    const GlLib *gl = g->gl;
    gles2_drop_target(g);
    for (uint32_t i = 0; i < PROG_COUNT; i++) if (g->progs[i].id) gl->glDeleteProgram(g->progs[i].id);
    memset(g->progs, 0, sizeof(g->progs));
    if (g->atlas_tex) gl->glDeleteTextures(1, &g->atlas_tex);
    if (g->vbo) gl->glDeleteBuffers(1, &g->vbo);
    if (g->ebo) gl->glDeleteBuffers(1, &g->ebo);
    g->atlas_tex = g->vbo = g->ebo = 0u;
}

// Sizes this frame's target to the window, in pixels, and makes the context current.
static bool gles2_prepare_target(UiGles2 *g) {
    const GlLib *gl = g->gl;
    uint32_t w, h;
    gles2_window_px(g, &w, &h);
    if (g->headless) {
        if (!gles2_make_current(g)) return false;
        if (g->fbo && g->px_w == w && g->px_h == h) return true;
        gles2_drop_target(g);
        (void)gles2_take_error(g);
        g->fbo_tex = gles2_make_texture(g, GL_NEAREST);
        gl->glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, (GLsizei)w, (GLsizei)h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        gl->glGenFramebuffers(1, &g->fbo);
        gl->glBindFramebuffer(GL_FRAMEBUFFER, g->fbo);
        gl->glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, g->fbo_tex, 0);
        g->px_w = w;
        g->px_h = h;
        if (g->fbo && gl->glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE &&
            gles2_take_error(g) == GL_NO_ERROR) return true;
        fprintf(stderr, "ui gles2: no %ux%u offscreen target\n", w, h);
        gles2_drop_target(g);
        return false;
    }
    if (g->surf_retired || g->egl_surf == EGL_NO_SURFACE) {
        if (g->lost || !g->egl_ctx) return false;
        gles2_close_surface(g);
        if (!gles2_open_surface(g)) return false;
    } else if (g->wl_win && (g->win_w != w || g->win_h != h)) {
        // Takes effect with the next buffer, which this frame's first draw asks for.
        g_wl.wl_egl_window_resize(g->wl_win, (int)w, (int)h, 0, 0);
        g->win_w = w;
        g->win_h = h;
    }
    if (!gles2_make_current(g)) return false;
    if (g->kind == UI_SURFACE_XCB) {
        // An X11 buffer is the size of the window, which may be ahead of the shell's or behind it.
        EGLint sw = 0, sh = 0;
        if (g->egl->eglQuerySurface(g->dpy, g->egl_surf, EGL_WIDTH, &sw) && sw > 0) w = (uint32_t)sw;
        if (g->egl->eglQuerySurface(g->dpy, g->egl_surf, EGL_HEIGHT, &sh) && sh > 0) h = (uint32_t)sh;
    }
    g->px_w = w;
    g->px_h = h;
    return true;
}

static UiGpu *gles2_create(const UiSurface *surf, uint32_t width_pt, uint32_t height_pt, float scale) {
    if (!gles2_load_libs()) return NULL;
    UiGles2 *g = calloc(1, sizeof(UiGles2));
    if (!g) return NULL;
    g->base.ops = &g_gles2_backend;
    g->egl = &g_egl;
    g->gl = &g_gl;
    g->width_pt = width_pt > 0u ? width_pt : 1u;
    g->height_pt = height_pt > 0u ? height_pt : 1u;
    g->scale = (isfinite(scale) && scale >= 0.25f) ? scale : 1.0f;
    g->max_dim = UI_MAX_IMAGE_DIM;
    g->headless = !surf || surf->kind == UI_SURFACE_HEADLESS;
    g->kind = g->headless ? UI_SURFACE_HEADLESS : surf->kind;
    if (g->kind == UI_SURFACE_WAYLAND && surf->display && surf->wl_surface) {
        g->wl_display = surf->display;
        g->wl_surface = surf->wl_surface;
        if (!gles2_load_wayland()) { gles2_destroy(&g->base); return NULL; }
    } else if (g->kind == UI_SURFACE_XCB && surf->xcb_window != 0u) {
        g->xcb_window = surf->xcb_window;
    } else if (!g->headless) {
        fprintf(stderr, "ui gles2: invalid surface descriptor (kind=%d)\n", (int)surf->kind);
        gles2_destroy(&g->base);
        return NULL;
    }
    if (!gles2_open(g, EGL_NO_CONTEXT)) {
        fprintf(stderr, "ui gles2: no OpenGL ES 2.0 context (EGL 0x%x)\n", (unsigned)g->egl->eglGetError());
        gles2_destroy(&g->base);
        return NULL;
    }
    g->text = ui_text_create(g->scale);
    g->verts = gles2_alloc(1u, VERT_BYTES);
    g->glyphs = gles2_alloc(MAX_GLYPHS, sizeof(GlyphInst));
    g->clips = gles2_alloc(MAX_CLIPS, sizeof(ClipRect));
    // A headless target is read back without a frame, so it is made now.
    if (!g->text || !g->verts || !g->glyphs || !g->clips || !gles2_init_context(g) ||
        (g->headless && !gles2_prepare_target(g))) {
        fprintf(stderr, "ui gles2: could not build the renderer\n");
        gles2_destroy(&g->base);
        return NULL;
    }
    return &g->base;
}

// An EGLConfig's alpha cannot change, so the context is made again with one that has it. Images uploaded
// before now move over through a shared context.
static void gles2_enable_transparency(UiGpu *base) {
    UiGles2 *g = (UiGles2 *)base;
    EGLint got = 0;
    if (g->headless || g->transparent || !gles2_make_current(g)) return;
    if (!gles2_choose_config(g, EGL_WINDOW_BIT, 8, &got) || got < 8) return;
    bool any_image = false;
    for (uint32_t i = 0; i < MAX_IMAGES + UI_MAX_EXTERNAL; i++) any_image = any_image || g->images[i];
    EGLContext old = g->egl_ctx;
    EGLDisplay old_dpy = g->dpy;
    gles2_drop_objects(g);
    gles2_close_surface(g);
    g->egl_ctx = EGL_NO_CONTEXT;
    g->transparent = true;
    bool ok = any_image && gles2_open(g, old);
    if (!ok) {
        memset(g->images, 0, sizeof(g->images));
        ok = gles2_open(g, EGL_NO_CONTEXT);
    }
    if (!ok) {
        // An opaque window beats none.
        g->transparent = false;
        ok = gles2_open(g, EGL_NO_CONTEXT);
    }
    (void)g->egl->eglDestroyContext(old_dpy, old);
    if (!ok || !gles2_init_context(g)) {
        fprintf(stderr, "ui gles2: could not make the window transparent\n");
        g->lost = true;
    }
}

static void gles2_set_theme(UiGpu *base, bool light) {
    ((UiGles2 *)base)->theme_light = light;
}

static uint32_t gles2_max_dim(const UiGpu *base) {
    return ((const UiGles2 *)base)->max_dim;
}

static void gles2_resize(UiGpu *base, uint32_t width_pt, uint32_t height_pt, float scale) {
    UiGles2 *g = (UiGles2 *)base;
    if (width_pt > 0u) g->width_pt = width_pt;
    if (height_pt > 0u) g->height_pt = height_pt;
    if (isfinite(scale) && scale >= 0.25f && scale != g->scale) {
        g->scale = scale;
        ui_text_set_scale(g->text, scale);
    }
    // A window takes its new size once, in the next frame, however many resizes come before it.
    if (g->headless) (void)gles2_prepare_target(g);
}

static void gles2_retire_swapchain(UiGpu *base) {
    ((UiGles2 *)base)->surf_retired = true;
}

static bool gles2_register_face(UiGpu *base, uint32_t face, const uint8_t *spec, uint64_t spec_len, uint32_t weight) {
    UiGles2 *g = (UiGles2 *)base;
    bool ok = ui_text_register_face(g->text, face, spec, spec_len, weight);
    ui_linux_measure_note_face(g->text, face, spec, spec_len, weight, ok);
    return ok;
}

static uint32_t gles2_upload_image(UiGpu *base, uint32_t image, const uint8_t *rgba, uint64_t len, uint32_t w, uint32_t h) {
    UiGles2 *g = (UiGles2 *)base;
    const GlLib *gl = g->gl;
    if (!rgba || w == 0u || h == 0u || w > g->max_dim || h > g->max_dim) return 0u;
    if ((uint64_t)w * (uint64_t)h * 4u > len) return 0u;
    uint32_t slot;
    if (image == 0u) {
        for (slot = 0u; slot < MAX_IMAGES && g->images[slot]; slot++) {}
        if (slot == MAX_IMAGES) return 0u;
    } else {
        slot = gles2_image_index(image);
        if (slot == UINT32_MAX) return 0u;
    }
    if (!gles2_make_current(g)) return 0u;
    (void)gles2_take_error(g);
    // A new texture every upload: the one a frame may still be reading is never written.
    GLuint tex = gles2_make_texture(g, GL_LINEAR);
    if (!tex) return 0u;
    gl->glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    gl->glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, (GLsizei)w, (GLsizei)h, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
    if (gles2_take_error(g) != GL_NO_ERROR) {
        gl->glDeleteTextures(1, &tex);
        return 0u;
    }
    if (g->images[slot]) gl->glDeleteTextures(1, &g->images[slot]);
    g->images[slot] = tex;
    // Now, not with the next frame: a covered window draws none, and would hold every texture replaced.
    gl->glFlush();
    return image ? image : slot + 1u;
}

static void gles2_release_image(UiGpu *base, uint32_t image) {
    UiGles2 *g = (UiGles2 *)base;
    uint32_t slot = gles2_image_index(image);
    if (slot == UINT32_MAX || !g->images[slot]) return;
    if (!gles2_make_current(g)) return;
    g->gl->glDeleteTextures(1, &g->images[slot]);
    g->images[slot] = 0u;
}

static UiText *gles2_text(UiGpu *base) {
    return ((UiGles2 *)base)->text;
}

// Held for the next frame.
static void gles2_set_icon_run_prefix(UiGpu *base, uint32_t count) {
    ((UiGles2 *)base)->icon_run_prefix = count;
}

// Like present, set/cancel on the owner thread. No hook survives a successful draw.
static bool gles2_post_next(UiGpu *base, UiLinuxPostPass fn, void *ctx) {
    UiGles2 *g = (UiGles2 *)base;
    if (!g->headless) return false;
    g->post_next = fn;
    g->post_ctx = fn ? ctx : NULL;
    return true;
}

// ---- Frames ----

// A larger array of the same kind, or NULL when `need` already fits or there is no memory. The caller
// frees the old one; nothing is copied.
static void *gles2_grow(uint32_t *cap, uint64_t need, size_t stride, uint32_t initial) {
    if (need <= *cap) return NULL;
    uint64_t next = *cap ? *cap : initial;
    while (next < need) next *= 2u;
    if (next > UINT32_MAX || next > SIZE_MAX / stride) return NULL;
    void *items = gles2_alloc((size_t)next, stride);
    if (items) *cap = (uint32_t)next;
    return items;
}

// What does not fit is not drawn, and the first such frame says so.
static void gles2_reserve_frame(UiGles2 *g, uint32_t quads, uint32_t tris, uint32_t strokes, uint32_t images) {
    void *items = gles2_grow(&g->quad_cap, quads, sizeof(QuadInst), INITIAL_QUADS);
    if (items) { free(g->quads); g->quads = items; }
    items = gles2_grow(&g->tri_cap, tris, sizeof(TriInst), INITIAL_TRIS);
    if (items) { free(g->tris); g->tris = items; }
    items = gles2_grow(&g->stroke_cap, strokes, sizeof(StrokeInst), INITIAL_STROKES);
    if (items) { free(g->strokes); g->strokes = items; }
    items = gles2_grow(&g->image_cap, images, sizeof(ImageInst), INITIAL_IMAGE_INSTS);
    if (items) { free(g->imgs); g->imgs = items; }
    if (!g->short_reported && (quads > g->quad_cap || tris > g->tri_cap || strokes > g->stroke_cap || images > g->image_cap)) {
        g->short_reported = true;
        fprintf(stderr, "ui gles2: no memory to draw a frame whole: room for %u of %u quads, %u of %u triangles, "
                "%u of %u strokes, %u of %u images\n", g->quad_cap, quads, g->tri_cap, tris,
                g->stroke_cap, strokes, g->image_cap, images);
    }
}

// The caller's instances, or a copy when they are not aligned as their type says: on 32-bit ARM malloc
// aligns to 8, and copying one by its type would fault. NULL when there is no memory for the copy.
static const void *gles2_aligned(UiGles2 *g, int slot, const void *src, uint32_t count, size_t stride) {
    if (!src || count == 0u || ((uintptr_t)src & 15u) == 0u) return src;
    if (count > SIZE_MAX / stride) return NULL;
    size_t bytes = (size_t)count * stride;
    if (bytes > g->aligned_cap[slot]) {
        free(g->aligned[slot]);
        g->aligned[slot] = gles2_alloc(1u, bytes);
        g->aligned_cap[slot] = g->aligned[slot] ? bytes : 0u;
        if (!g->aligned[slot]) return NULL;
    }
    memcpy(g->aligned[slot], src, bytes);
    return g->aligned[slot];
}

enum { RUNS_ICON, RUNS_CALLER, RUNS_KINDS };

// One layer, base or overlay: a range of each instance array sorted by band, and the glyphs of each band.
typedef struct {
    uint32_t mask[UI_BAND_MASK_WORDS];
    uint32_t q, q_end, t, t_end, i, i_end, s, s_end;
    uint32_t run_mask[RUNS_KINDS][UI_BAND_MASK_WORDS];
    uint32_t first[RUNS_KINDS][UI_MAX_DRAW_BAND + 1u];
    uint32_t count[RUNS_KINDS][UI_MAX_DRAW_BAND + 1u];
} Layer;

// Shapes one kind of run in one layer from glyph `start` on, and answers where the glyphs end.
static uint32_t gles2_shape_layer(UiGles2 *g, Layer *layer, bool overlay, int kind, const TextRun *runs, uint32_t run_count,
                                  const uint8_t *text_bytes, uint64_t text_len, uint32_t start, uint32_t fb_cn) {
    memset(layer->count[kind], 0, sizeof(layer->count[kind]));
    const uint32_t *mask = layer->run_mask[kind];
    for (uint32_t b = ui_band_mask_next(mask, 0u); b <= UI_MAX_DRAW_BAND && start < MAX_GLYPHS; b = ui_band_mask_next(mask, b + 1u)) {
        uint32_t wrote = ui_text_shape_band(g->text, runs, run_count, text_bytes, text_len, overlay,
            g->glyphs, start, MAX_GLYPHS, g->clips, &g->clip_count, MAX_CLIPS, fb_cn, (int32_t)b);
        if (wrote > MAX_GLYPHS - start) wrote = MAX_GLYPHS - start;
        layer->first[kind][b] = start;
        layer->count[kind][b] = wrote;
        start += wrote;
    }
    return start;
}

static void gles2_draw_layer(UiGles2 *g, Layer *l) {
    for (uint32_t b = ui_band_mask_next(l->mask, 0u); b <= UI_MAX_DRAW_BAND; b = ui_band_mask_next(l->mask, b + 1u)) {
        uint32_t end = ui_quad_band_end(g->quads, l->q, l->q_end, b);
        for (; l->q < end; l->q++) gles2_draw_quad(g, &g->quads[l->q]);
        end = ui_tri_band_end(g->tris, l->t, l->t_end, b);
        for (; l->t < end; l->t++) gles2_draw_tri(g, &g->tris[l->t]);
        end = ui_image_band_end(g->imgs, l->i, l->i_end, b);
        for (; l->i < end; l->i++) gles2_draw_image(g, &g->imgs[l->i]);
        end = ui_stroke_band_end(g->strokes, l->s, l->s_end, b);
        for (; l->s < end; l->s++) gles2_draw_stroke(g, &g->strokes[l->s]);
        for (int kind = 0; kind < RUNS_KINDS; kind++) {
            if (ui_band_mask_has(l->run_mask[kind], b)) gles2_draw_glyphs(g, l->first[kind][b], l->count[kind][b]);
        }
    }
}

// Sends the atlas rows written since the last frame, or all of them to a new texture.
static void gles2_upload_atlas(UiGles2 *g) {
    const GlLib *gl = g->gl;
    uint32_t y0 = 0u, y1 = 0u;
    bool dirty = ui_text_take_dirty(g->text, &y0, &y1);
    if (g->atlas_stale) {
        y0 = 0u;
        y1 = UI_ATLAS_DIM;
    } else if (!dirty) {
        return;
    }
    const uint8_t *px = ui_text_atlas(g->text);
    if (!px || y1 <= y0) return;
    gl->glActiveTexture(GL_TEXTURE0);
    gl->glBindTexture(GL_TEXTURE_2D, g->atlas_tex);
    gl->glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    gl->glTexSubImage2D(GL_TEXTURE_2D, 0, 0, (GLint)y0, UI_ATLAS_DIM, (GLsizei)(y1 - y0), g->atlas_fmt, GL_UNSIGNED_BYTE,
                        px + (size_t)y0 * UI_ATLAS_DIM);
    g->atlas_stale = false;
}

// Binds and clears the target, and puts every state this file relies on where the caches say it is.
// Uploads and a post pass may have left any of it changed.
static void gles2_begin_frame(UiGles2 *g) {
    const GlLib *gl = g->gl;
    g->kx = (float)g->px_w / (float)g->width_pt;
    g->ky = (float)g->px_h / (float)g->height_pt;
    g->ix = (float)g->width_pt / (float)g->px_w;
    g->iy = (float)g->height_pt / (float)g->px_h;
    g->aa = 0.5f / maxf(g->scale, 1.0f);
    // A window blended over others by the compositor is blended as sRGB bytes, and wants the plain alpha.
    bool see_through = g->transparent || g->post_next;
    g->shadow_exp = see_through ? 1.0f : 1.0f / 2.2f;

    gl->glBindFramebuffer(GL_FRAMEBUFFER, g->headless ? g->fbo : 0u);
    if (g->headless && g->has_discard) {
        static const GLenum color[1] = { GL_COLOR_ATTACHMENT0 };
        gl->glDiscardFramebufferEXT(GL_FRAMEBUFFER, 1, color);
    }
    gl->glViewport(0, 0, (GLsizei)g->px_w, (GLsizei)g->px_h);
    gl->glDisable(GL_SCISSOR_TEST);
    gl->glDisable(GL_DEPTH_TEST);
    gl->glDisable(GL_STENCIL_TEST);
    gl->glDisable(GL_CULL_FACE);
    gl->glDisable(GL_DITHER);
    gl->glEnable(GL_BLEND);
    gl->glBlendEquation(GL_FUNC_ADD);
    gl->glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    gl->glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    float r = g->theme_light ? 236.0f / 255.0f : 22.0f / 255.0f, b = g->theme_light ? 236.0f / 255.0f : 24.0f / 255.0f;
    if (see_through) gl->glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
    else gl->glClearColor(r, r, b, 1.0f);
    gl->glClear(GL_COLOR_BUFFER_BIT);
    // The clear made an opaque window's alpha 1. Nothing may change it: scanout can show it.
    if (!g->headless && !g->transparent) gl->glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_FALSE);

    gl->glBindBuffer(GL_ARRAY_BUFFER, g->vbo);
    gl->glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, g->ebo);
    for (uint32_t i = 0; i < MAX_ATTRIBS; i++) gl->glDisableVertexAttribArray(i);
    gl->glActiveTexture(GL_TEXTURE0);
    gl->glBindTexture(GL_TEXTURE_2D, 0u);
    g->attrib_mask = 0u;
    g->cur_prog = PROG_COUNT;
    g->cur_blend = BLEND_OVER;
    g->cur_tex = 0u;
    g->cur_clip = (ClipState){ 0 };
    g->batch.units = 0u;
    // Never 0, which a new program's serials are.
    g->frame_serial = g->frame_serial == UINT32_MAX ? 1u : g->frame_serial + 1u;
    g->clip_serial = g->clip_serial == UINT32_MAX ? 1u : g->clip_serial + 1u;
}

// Shows the frame. The whole window was drawn, so all of it is damaged.
static bool gles2_present(UiGles2 *g) {
    const EglLib *egl = g->egl;
    const EGLint all[4] = { 0, 0, (EGLint)g->px_w, (EGLint)g->px_h };
    EGLBoolean ok = g->has_damage ? egl->eglSwapBuffersWithDamageKHR(g->dpy, g->egl_surf, all, 1)
                                  : egl->eglSwapBuffers(g->dpy, g->egl_surf);
    if (ok) return true;
    EGLint err = egl->eglGetError();
    if (err == EGL_CONTEXT_LOST) g->lost = true;
    g->surf_retired = true;
    if (!g->error_reported) fprintf(stderr, "ui gles2: a frame was not presented (EGL 0x%x)\n", (unsigned)err);
    g->error_reported = true;
    return false;
}

static uint64_t gles2_render_scene(
    UiGpu *base,
    const TriInst *tris, uint32_t tri_count,
    const QuadInst *quads, uint32_t quad_count,
    const TextRun *runs, uint32_t run_count,
    const uint8_t *text_bytes, uint64_t text_len,
    const StrokeInst *strokes, uint32_t stroke_count,
    const ImageInst *images, uint32_t image_count,
    const ClipRect *clips, uint32_t clip_count,
    float sidebar_w_pt
) {
    UiGles2 *g = (UiGles2 *)base;
    uint32_t icon_runs = g->icon_run_prefix;
    g->icon_run_prefix = 0u;
    if (icon_runs > run_count) icon_runs = run_count;
    if (!gles2_prepare_target(g)) return 0u;

    quads = gles2_aligned(g, ALIGN_QUADS, quads, quad_count, sizeof(QuadInst));
    tris = gles2_aligned(g, ALIGN_TRIS, tris, tri_count, sizeof(TriInst));
    runs = gles2_aligned(g, ALIGN_RUNS, runs, run_count, sizeof(TextRun));
    strokes = gles2_aligned(g, ALIGN_STROKES, strokes, stroke_count, sizeof(StrokeInst));
    images = gles2_aligned(g, ALIGN_IMAGES, images, image_count, sizeof(ImageInst));
    gles2_reserve_frame(g, quads ? quad_count : 0u, tris ? tri_count : 0u, strokes ? stroke_count : 0u, images ? image_count : 0u);
    bool fresh = ui_text_begin_frame(g->text);

    // The frame's own clips take slots 0..fb_cn; shaping appends the runs' after them.
    uint32_t fb_cn = clips ? (clip_count < MAX_CLIPS ? clip_count : MAX_CLIPS) : 0u;
    if (fb_cn > 0u) memcpy(g->clips, (const void *)clips, (size_t)fb_cn * sizeof(ClipRect));

    // Each array holds its base instances then its overlay ones, both sorted by band.
    Layer low = { 0 }, over = { 0 };
    uint32_t mask[UI_BAND_MASK_WORDS], over_mask[UI_BAND_MASK_WORDS], n = 0u, over_n = 0u;
#define PARTITION(fn, src, src_n, dst, cap, at)                                                     \
    fn(src, src ? src_n : 0u, fb_cn, dst, cap, &n, NULL, mask, &over_n, NULL, over_mask);           \
    low.at##_end = over.at = n;                                                                     \
    over.at##_end = n + over_n;                                                                     \
    ui_band_mask_or(low.mask, mask);                                                                \
    ui_band_mask_or(over.mask, over_mask)
    PARTITION(ui_partition_quads_banded, quads, quad_count, g->quads, g->quad_cap, q);
    PARTITION(ui_partition_tris_banded, tris, tri_count, g->tris, g->tri_cap, t);
    PARTITION(ui_partition_images_banded, images, image_count, g->imgs, g->image_cap, i);
    PARTITION(ui_partition_strokes_banded, strokes, stroke_count, g->strokes, g->stroke_cap, s);
#undef PARTITION
    if (runs && text_bytes) {
        for (uint32_t i = 0u; i < run_count; i++) {
            Layer *l = (runs[i].align & UI_RUN_OVERLAY) != 0u ? &over : &low;
            ui_band_mask_set(l->run_mask[i < icon_runs ? RUNS_ICON : RUNS_CALLER], ui_run_band(&runs[i]));
        }
        for (int kind = 0; kind < RUNS_KINDS; kind++) {
            ui_band_mask_or(low.mask, low.run_mask[kind]);
            ui_band_mask_or(over.mask, over.run_mask[kind]);
        }
        // Caller text is shaped first so it always has first claim on MAX_GLYPHS, and drawn last. When
        // earlier frames' glyphs leave no room in the atlas for this one's, it starts over and the whole
        // frame is shaped again. A frame too big for an empty atlas draws what fits.
        do {
            g->clip_count = fb_cn;
            uint32_t at = gles2_shape_layer(g, &low, false, RUNS_CALLER, runs + icon_runs, run_count - icon_runs, text_bytes, text_len, 0u, fb_cn);
            at = gles2_shape_layer(g, &over, true, RUNS_CALLER, runs + icon_runs, run_count - icon_runs, text_bytes, text_len, at, fb_cn);
            at = gles2_shape_layer(g, &low, false, RUNS_ICON, runs, icon_runs, text_bytes, text_len, at, fb_cn);
            (void)gles2_shape_layer(g, &over, true, RUNS_ICON, runs, icon_runs, text_bytes, text_len, at, fb_cn);
        } while (!fresh && (fresh = ui_text_begin_frame(g->text)));
    } else {
        g->clip_count = fb_cn;
    }

    uint64_t t0 = gles2_now_ns();
    (void)gles2_take_error(g);
    gles2_upload_atlas(g);
    gles2_begin_frame(g);
    if (isfinite(sidebar_w_pt) && sidebar_w_pt > 0.0f) {
        // A dark backing where the Mac would show its vibrancy view, behind everything.
        static const uint8_t rgba[4] = { 24, 24, 26, 255 };
        const Clip all = { .px = px_target(g) };
        gles2_put_solid(g, BLEND_OVER, &all, px_covered(g, (Box){ 0.0f, 0.0f, sidebar_w_pt, (float)g->height_pt }), rgba);
    }
    gles2_draw_layer(g, &low);
    gles2_draw_layer(g, &over);
    gles2_flush(g);
    g->gl->glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    if (g->post_next) {
        UiLinuxPostPass fn = g->post_next;
        void *ctx = g->post_ctx;
        g->post_next = NULL;
        g->post_ctx = NULL;
        fn(ctx, g->egl_ctx, g, (void *)(uintptr_t)g->fbo_tex, g->px_w, g->px_h);
        // The hook may have made its own context current.
        if (!gles2_make_current(g)) return 0u;
    }
    GLenum err = gles2_take_error(g);
    if (err != GL_NO_ERROR && !g->error_reported) {
        g->error_reported = true;
        fprintf(stderr, "ui gles2: GL error 0x%x while drawing a frame\n", err);
    }
    if (g->headless) g->gl->glFinish();
    else if (!gles2_present(g)) return 0u;
    uint64_t us = (gles2_now_ns() - t0) / 1000uLL;
    return us > 0uLL ? us : 1uLL;
}

// ---- Reading back ----

static uint64_t gles2_read_pixels(UiGpu *base, uint8_t *dst, uint64_t dst_cap) {
    UiGles2 *g = (UiGles2 *)base;
    const GlLib *gl = g->gl;
    if (!g->headless || !g->fbo || g->px_w == 0u || g->px_h == 0u) return 0uLL;
    if (dst_cap == 0uLL) return ((uint64_t)g->px_w << 32) | (uint64_t)g->px_h;
    uint64_t row = (uint64_t)g->px_w * 4uLL, total = row * (uint64_t)g->px_h;
    if (!dst || dst_cap < total || total > (uint64_t)SIZE_MAX || !gles2_make_current(g)) return 0uLL;
    (void)gles2_take_error(g);
    gl->glBindFramebuffer(GL_FRAMEBUFFER, g->fbo);
    gl->glPixelStorei(GL_PACK_ALIGNMENT, 1);
    gl->glReadPixels(0, 0, (GLsizei)g->px_w, (GLsizei)g->px_h, GL_RGBA, GL_UNSIGNED_BYTE, dst);
    if (gles2_take_error(g) != GL_NO_ERROR) return 0uLL;
    // GL's rows run from the bottom and its bytes are RGBA: swap both in place.
    for (uint32_t y = 0u; y < (g->px_h + 1u) / 2u; y++) {
        uint8_t *a = dst + (size_t)y * (size_t)row, *b = dst + (size_t)(g->px_h - 1u - y) * (size_t)row;
        for (size_t x = 0u; x < (size_t)row; x += 4u) {
            const uint8_t p[4] = { a[x + 2u], a[x + 1u], a[x], a[x + 3u] };
            const uint8_t q[4] = { b[x + 2u], b[x + 1u], b[x], b[x + 3u] };
            memcpy(a + x, q, 4u);
            memcpy(b + x, p, 4u);
        }
    }
    return total;
}

// PNG writing without a PNG library, as wgpu_linux.c does it: rows filtered Sub (1), wrapped in
// single-block fixed-Huffman deflate (falling back to stored blocks when incompressible).
static uint32_t gles2_crc32(uint32_t crc, const uint8_t *p, size_t n) {
    crc = ~crc;
    for (size_t i = 0; i < n; i++) {
        crc ^= p[i];
        for (int k = 0; k < 8; k++) crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
    }
    return ~crc;
}

static void gles2_put_be32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}

static bool gles2_write_chunk(FILE *fp, const char *type, const uint8_t *data, uint32_t len) {
    uint8_t head[8], tail[4];
    gles2_put_be32(head, len);
    memcpy(head + 4, type, 4);
    uint32_t crc = gles2_crc32(0, head + 4, 4);
    if (len > 0u) crc = gles2_crc32(crc, data, len);
    gles2_put_be32(tail, crc);
    return fwrite(head, 1, 8, fp) == 8 && (len == 0u || fwrite(data, 1, len, fp) == len) && fwrite(tail, 1, 4, fp) == 4;
}

typedef struct {
    uint8_t *out;
    size_t   cap, len;
    uint32_t bits, nbits;
    bool     full;
} DeflateBits;

static void deflate_put(DeflateBits *w, uint32_t val, uint32_t n) {
    if (w->full) return;
    w->bits |= val << w->nbits;
    w->nbits += n;
    while (w->nbits >= 8u) {
        if (w->len >= w->cap) { w->full = true; return; }
        w->out[w->len++] = (uint8_t)w->bits;
        w->bits >>= 8u;
        w->nbits -= 8u;
    }
}

// Huffman codes go most significant bit first, everything else least.
static void deflate_code(DeflateBits *w, uint32_t code, uint32_t n) {
    uint32_t rev = 0u;
    for (uint32_t i = 0u; i < n; i++) rev = (rev << 1u) | ((code >> i) & 1u);
    deflate_put(w, rev, n);
}

static void deflate_symbol(DeflateBits *w, uint32_t sym) {
    if (sym <= 143u)      deflate_code(w, 0x30u + sym, 8u);
    else if (sym <= 255u) deflate_code(w, 0x190u + (sym - 144u), 9u);
    else if (sym <= 279u) deflate_code(w, sym - 256u, 7u);
    else                  deflate_code(w, 0xC0u + (sym - 280u), 8u);
}

static uint32_t gles2_adler32(const uint8_t *p, size_t n) {
    uint32_t a = 1u, b = 0u;
    for (size_t i = 0u; i < n;) {
        size_t end = n - i > 5552u ? i + 5552u : n;
        for (; i < end; i++) { a += p[i]; b += a; }
        a %= 65521u;
        b %= 65521u;
    }
    return (b << 16u) | a;
}

// Single-block RFC 1950/1951 fixed-Huffman deflate. Returns 0 if cap is reached or there is no memory.
static size_t gles2_deflate(const uint8_t *src, size_t n, uint8_t *out, size_t cap, uint32_t adler) {
    static const uint16_t lbase[29] = {
        3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
        35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258
    };
    static const uint8_t lext[29] = {
        0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0
    };
    static const uint16_t dbase[30] = {
        1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193,
        257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577
    };
    static const uint8_t dext[30] = {
        0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13
    };
    enum { HASH_BITS = 14 };
    if (cap < 10u) return 0u;
    // The last place each three-byte hash was seen, from 1 so 0 means never.
    uint32_t *seen = calloc((size_t)1 << HASH_BITS, sizeof(uint32_t));
    if (!seen) return 0u;
    out[0] = 0x78u;
    out[1] = 0x01u;
    DeflateBits w = { .out = out + 2, .cap = cap - 6u };
    deflate_put(&w, 3u, 3u); // BFINAL=1, BTYPE=01 (fixed Huffman)
    for (size_t i = 0u; i < n && !w.full;) {
        size_t len = 0u, dist = 0u;
        if (i + 3u <= n) {
            uint32_t h = ((uint32_t)src[i] << 16u) | ((uint32_t)src[i + 1u] << 8u) | src[i + 2u];
            h = (h * 0x1E35A7BDu) >> (32u - HASH_BITS);
            size_t p = seen[h];
            seen[h] = (uint32_t)(i + 1u);
            if (p > 0u && i - (p - 1u) <= 32768u && memcmp(src + p - 1u, src + i, 3u) == 0) {
                size_t lim = n - i < 258u ? n - i : 258u;
                dist = i - (p - 1u);
                for (len = 3u; len < lim && src[i + len - dist] == src[i + len]; len++) {}
            }
        }
        if (len == 0u) {
            deflate_symbol(&w, src[i++]);
            continue;
        }
        uint32_t li = 0u, di = 0u;
        while (li < 28u && len >= lbase[li + 1u]) li++;
        while (di < 29u && dist >= dbase[di + 1u]) di++;
        deflate_symbol(&w, 257u + li);
        deflate_put(&w, (uint32_t)(len - lbase[li]), lext[li]);
        deflate_code(&w, di, 5u);
        deflate_put(&w, (uint32_t)(dist - dbase[di]), dext[di]);
        i += len;
    }
    free(seen);
    deflate_symbol(&w, 256u);
    if (w.nbits > 0u) deflate_put(&w, 0u, 8u - w.nbits);
    if (w.full) return 0u;
    gles2_put_be32(out + 2u + w.len, adler);
    return w.len + 6u;
}

static bool gles2_write_png(const char *path, const uint8_t *rgba, uint32_t w, uint32_t h) {
    size_t bpr = (size_t)w * 4u, row = bpr + 1u;
    if ((size_t)h > 0x7FFFFFFFu / row) return false;
    size_t raw_len = row * (size_t)h;
    // Room for stored blocks, which any image fits.
    size_t z_cap = 2u + raw_len + (raw_len + 65534u) / 65535u * 5u + 4u;
    if (z_cap > 0x7FFFFFFFu) return false;
    uint8_t *raw = malloc(raw_len), *z = malloc(z_cap);
    if (!raw || !z) { free(raw); free(z); return false; }
    // PNG Sub filter (1): turns flat UI fills and horizontal gradients into zero runs.
    for (uint32_t y = 0u; y < h; y++) {
        uint8_t *dst = raw + (size_t)y * row;
        const uint8_t *src = rgba + (size_t)y * bpr;
        dst[0] = 1u;
        for (size_t x = 0u; x < bpr; x++) dst[1u + x] = (uint8_t)(src[x] - (x >= 4u ? src[x - 4u] : 0u));
    }
    uint32_t adler = gles2_adler32(raw, raw_len);
    size_t len = gles2_deflate(raw, raw_len, z, z_cap, adler);
    if (len == 0u) {
        z[0] = 0x78u;
        z[1] = 0x01u;
        len = 2u;
        for (size_t pos = 0u; pos < raw_len;) {
            size_t n = raw_len - pos < 65535u ? raw_len - pos : 65535u;
            const uint8_t head[5] = { pos + n == raw_len, (uint8_t)n, (uint8_t)(n >> 8u), (uint8_t)~n, (uint8_t)(~n >> 8u) };
            memcpy(z + len, head, 5u);
            memcpy(z + len + 5u, raw + pos, n);
            len += 5u + n;
            pos += n;
        }
        gles2_put_be32(z + len, adler);
        len += 4u;
    }
    free(raw);
    FILE *fp = fopen(path, "wb");
    bool ok = fp != NULL;
    if (ok) {
        static const uint8_t sig[8] = { 0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n' };
        static const uint8_t srgb_intent[1] = { 0 }; // Perceptual sRGB
        uint8_t ihdr[13] = { [8] = 8, [9] = 6 };
        gles2_put_be32(ihdr, w);
        gles2_put_be32(ihdr + 4, h);
        ok = fwrite(sig, 1, 8, fp) == 8 && gles2_write_chunk(fp, "IHDR", ihdr, 13) &&
             gles2_write_chunk(fp, "sRGB", srgb_intent, 1) &&
             gles2_write_chunk(fp, "IDAT", z, (uint32_t)len) && gles2_write_chunk(fp, "IEND", NULL, 0);
        ok = fclose(fp) == 0 && ok;
    }
    free(z);
    return ok;
}

static bool gles2_save_png(UiGpu *base, const char *path) {
    UiGles2 *g = (UiGles2 *)base;
    uint64_t dim = path ? gles2_read_pixels(base, NULL, 0uLL) : 0uLL;
    uint64_t total = (dim >> 32) * (dim & 0xFFFFFFFFuLL) * 4uLL;
    if (total == 0uLL || total > (uint64_t)SIZE_MAX) return false;
    uint8_t *px = malloc((size_t)total);
    if (!px) return false;
    bool ok = gles2_read_pixels(base, px, total) == total;
    // The target holds BGRA read back from sRGB bytes multiplied by alpha: divide it out again, straight.
    for (size_t i = 0u; ok && i < (size_t)total; i += 4u) {
        uint32_t a = px[i + 3u];
        uint8_t out[3] = { 0 };
        for (size_t k = 0u; k < 3u && a > 0u; k++) {
            uint32_t v = a == 255u ? px[i + 2u - k] : (px[i + 2u - k] * 255u + a / 2u) / a;
            out[k] = (uint8_t)(v < 255u ? v : 255u);
        }
        memcpy(px + i, out, 3u);
    }
    ok = ok && gles2_write_png(path, px, g->px_w, g->px_h);
    free(px);
    return ok;
}

static void gles2_destroy(UiGpu *base) {
    UiGles2 *g = (UiGles2 *)base;
    if (g->egl_ctx) {
        if (gles2_make_current(g)) {
            for (uint32_t i = 0; i < MAX_IMAGES + UI_MAX_EXTERNAL; i++) {
                if (g->images[i]) g->gl->glDeleteTextures(1, &g->images[i]);
            }
            gles2_drop_objects(g);
        }
        // The surface goes before the shell takes down the window under it. The display stays
        // initialized: every EGL user of one native display shares it.
        gles2_close_surface(g);
        (void)g->egl->eglDestroyContext(g->dpy, g->egl_ctx);
    }
    ui_linux_measure_forget_text(g->text);
    ui_text_destroy(g->text);
    free(g->verts);
    free(g->quads);
    free(g->tris);
    free(g->strokes);
    free(g->imgs);
    free(g->glyphs);
    free(g->clips);
    for (int i = 0; i < ALIGN_SLOTS; i++) free(g->aligned[i]);
    free(g);
}

static const UiGpuBackend g_gles2_backend = {
    .name = "gles2",
    .create = gles2_create,
    .max_dim = gles2_max_dim,
    .enable_transparency = gles2_enable_transparency,
    .set_theme = gles2_set_theme,
    .resize = gles2_resize,
    .retire_swapchain = gles2_retire_swapchain,
    .render_scene = gles2_render_scene,
    .set_icon_run_prefix = gles2_set_icon_run_prefix,
    .register_face = gles2_register_face,
    .upload_image = gles2_upload_image,
    .release_image = gles2_release_image,
    .text = gles2_text,
    .save_png = gles2_save_png,
    .post_next = gles2_post_next,
    .read_pixels = gles2_read_pixels,
    .destroy = gles2_destroy,
};

const UiGpuBackend *ui_gles2_backend(void) { return &g_gles2_backend; }

#endif
