/* linden3d_gl.c -- part of linden3d.c (included at its end): the same renderer on the GPU.
 *
 * LINDEN_GPU=1 asks for it.  A render (op 16) is then drawn by OpenGL ES 3 -- natively through EGL with no window
 * (Mesa's surfaceless platform, or the display's default), in a page through WebGL 2 on a canvas of its own -- into
 * framebuffers of its own, and the picture read back into the frame's pixels: the 2D drawing over it, the PPM
 * frames and every test see the frame as they do the CPU's.  Where there is no GPU to be had (no libEGL, no context,
 * a missing extension, a shader that does not compile, a WebAssembly engine with no page round it) it says why once,
 * on stderr, and the CPU draws every frame as before.
 *
 * WHAT IT DRAWS IS WHAT THE CPU DRAWS (linden3d.c is the reference: test/linden_gpu.sh compares the two):
 *   1. the sun's map: every mesh drawn, both sides, depth only, into an SM x SM depth texture over the same box;
 *   2. into an HDR target the size of the view: the sky, per pixel; each mesh, its back faces culled, shaded as
 *      shade_row shades -- the light field's eight probes (or the sky's hemisphere), the sun through the map (3 x 3
 *      bilinear comparisons), every point light, the highlight, the emission, the fog toward the sun;
 *   3. the splats, over that: each a quad round its ellipse (the EWA projection, in the vertex shader), sorted far
 *      to near on the CPU (the depth sort the CPU's tiles use, read backwards) and blended over what is there, each
 *      tested against the meshes' depth -- which is the CPU's front-to-back blend, done in the other direction;
 *   4. bloom: the excess over white at a quarter size, blurred twice each way;
 *   5. the tone curve, by the CPU's own table, into bytes, read back.
 * What differs: the CPU stops blending a pixel when under 1/255 of it still shows, and approximates e^x; it looks the
 * light field up at every other pixel between two of a surface; the GPU's HDR target may hold half floats; its
 * texture filtering picks the level of detail as the GPU does.  A picture differs by a few levels in places.
 *
 * The world is uploaded when it changes (mesh_gen, tex_gen, cloud_gen, lf_gen); a frame uploads only its own: the
 * draws, the lights (a texture: as many as the frame has), the splats' order.
 *
 * GL IS LOADED BY NAME.  Natively nothing is linked: libEGL is opened when a game asks for the GPU, and every GL
 * function is found through eglGetProcAddress, so the plugin builds and runs where there is no GL at all.  The
 * names and numbers used are declared here (the Khronos headers' values). */
#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#include <emscripten/html5.h>
#include <GLES3/gl3.h>
#else
#include <dlfcn.h>
#include <stddef.h>
typedef unsigned int GLenum, GLuint, GLbitfield; typedef int GLint, GLsizei; typedef float GLfloat;
typedef unsigned char GLboolean, GLubyte; typedef char GLchar; typedef ptrdiff_t GLsizeiptr, GLintptr;
#define GL_FALSE 0
#define GL_TRUE 1
#define GL_NONE 0
#define GL_ZERO 0
#define GL_ONE 1
#define GL_TRIANGLES 0x0004
#define GL_TRIANGLE_STRIP 0x0005
#define GL_LESS 0x0201
#define GL_ONE_MINUS_SRC_ALPHA 0x0303
#define GL_BACK 0x0405
#define GL_CW 0x0900
#define GL_CCW 0x0901
#define GL_CULL_FACE 0x0B44
#define GL_DEPTH_TEST 0x0B71
#define GL_BLEND 0x0BE2
#define GL_UNPACK_ALIGNMENT 0x0CF5
#define GL_PACK_ALIGNMENT 0x0D05
#define GL_MAX_TEXTURE_SIZE 0x0D33
#define GL_TEXTURE_2D 0x0DE1
#define GL_UNSIGNED_BYTE 0x1401
#define GL_UNSIGNED_INT 0x1405
#define GL_FLOAT 0x1406
#define GL_DEPTH_COMPONENT 0x1902
#define GL_RED 0x1903
#define GL_RGB 0x1907
#define GL_RGBA 0x1908
#define GL_RENDERER 0x1F01
#define GL_VERSION 0x1F02
#define GL_EXTENSIONS 0x1F03
#define GL_NEAREST 0x2600
#define GL_LINEAR 0x2601
#define GL_LINEAR_MIPMAP_NEAREST 0x2701
#define GL_TEXTURE_MAG_FILTER 0x2800
#define GL_TEXTURE_MIN_FILTER 0x2801
#define GL_TEXTURE_WRAP_S 0x2802
#define GL_TEXTURE_WRAP_T 0x2803
#define GL_REPEAT 0x2901
#define GL_DEPTH_BUFFER_BIT 0x00000100
#define GL_COLOR_BUFFER_BIT 0x00004000
#define GL_RGBA8 0x8058
#define GL_CLAMP_TO_EDGE 0x812F
#define GL_TEXTURE_MAX_LEVEL 0x813D
#define GL_R32F 0x822E
#define GL_NUM_EXTENSIONS 0x821D
#define GL_TEXTURE0 0x84C0
#define GL_RGBA32F 0x8814
#define GL_RGBA16F 0x881A
#define GL_ARRAY_BUFFER 0x8892
#define GL_ELEMENT_ARRAY_BUFFER 0x8893
#define GL_STREAM_DRAW 0x88E0
#define GL_STATIC_DRAW 0x88E4
#define GL_FRAGMENT_SHADER 0x8B30
#define GL_VERTEX_SHADER 0x8B31
#define GL_COMPILE_STATUS 0x8B81
#define GL_LINK_STATUS 0x8B82
#define GL_INFO_LOG_LENGTH 0x8B84
#define GL_DEPTH_COMPONENT32F 0x8CAC
#define GL_FRAMEBUFFER_COMPLETE 0x8CD5
#define GL_COLOR_ATTACHMENT0 0x8CE0
#define GL_DEPTH_ATTACHMENT 0x8D00
#define GL_FRAMEBUFFER 0x8D40
#define GL_R8 0x8229
#endif

/* the functions, by name: a table filled at start (natively through eglGetProcAddress; in a page, Emscripten's own) */
#define GLFNS \
  X(const GLubyte *, GetString, (GLenum)) X(const GLubyte *, GetStringi, (GLenum, GLuint)) X(void, GetIntegerv, (GLenum, GLint *)) \
  X(GLenum, GetError, (void)) X(void, Viewport, (GLint, GLint, GLsizei, GLsizei)) X(void, Enable, (GLenum)) X(void, Disable, (GLenum)) \
  X(void, BlendFunc, (GLenum, GLenum)) X(void, DepthFunc, (GLenum)) X(void, DepthMask, (GLboolean)) X(void, CullFace, (GLenum)) \
  X(void, FrontFace, (GLenum)) X(void, Clear, (GLbitfield)) X(void, ClearColor, (GLfloat, GLfloat, GLfloat, GLfloat)) \
  X(void, ClearDepthf, (GLfloat)) X(void, Finish, (void)) \
  X(void, GenTextures, (GLsizei, GLuint *)) X(void, DeleteTextures, (GLsizei, const GLuint *)) X(void, BindTexture, (GLenum, GLuint)) \
  X(void, TexImage2D, (GLenum, GLint, GLint, GLsizei, GLsizei, GLint, GLenum, GLenum, const void *)) \
  X(void, TexParameteri, (GLenum, GLenum, GLint)) X(void, ActiveTexture, (GLenum)) X(void, PixelStorei, (GLenum, GLint)) \
  X(void, GenFramebuffers, (GLsizei, GLuint *)) X(void, DeleteFramebuffers, (GLsizei, const GLuint *)) \
  X(void, BindFramebuffer, (GLenum, GLuint)) X(void, FramebufferTexture2D, (GLenum, GLenum, GLenum, GLuint, GLint)) \
  X(GLenum, CheckFramebufferStatus, (GLenum)) X(void, ReadPixels, (GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, void *)) \
  X(void, GenBuffers, (GLsizei, GLuint *)) X(void, DeleteBuffers, (GLsizei, const GLuint *)) X(void, BindBuffer, (GLenum, GLuint)) \
  X(void, BufferData, (GLenum, GLsizeiptr, const void *, GLenum)) \
  X(void, GenVertexArrays, (GLsizei, GLuint *)) X(void, BindVertexArray, (GLuint)) X(void, EnableVertexAttribArray, (GLuint)) \
  X(void, VertexAttribPointer, (GLuint, GLint, GLenum, GLboolean, GLsizei, const void *)) \
  X(void, VertexAttribIPointer, (GLuint, GLint, GLenum, GLsizei, const void *)) X(void, VertexAttribDivisor, (GLuint, GLuint)) \
  X(GLuint, CreateShader, (GLenum)) X(void, ShaderSource, (GLuint, GLsizei, const GLchar *const *, const GLint *)) \
  X(void, CompileShader, (GLuint)) X(void, GetShaderiv, (GLuint, GLenum, GLint *)) \
  X(void, GetShaderInfoLog, (GLuint, GLsizei, GLsizei *, GLchar *)) X(GLuint, CreateProgram, (void)) \
  X(void, AttachShader, (GLuint, GLuint)) X(void, LinkProgram, (GLuint)) X(void, GetProgramiv, (GLuint, GLenum, GLint *)) \
  X(void, GetProgramInfoLog, (GLuint, GLsizei, GLsizei *, GLchar *)) X(void, UseProgram, (GLuint)) X(void, DeleteShader, (GLuint)) \
  X(GLint, GetUniformLocation, (GLuint, const GLchar *)) X(void, BindAttribLocation, (GLuint, GLuint, const GLchar *)) \
  X(void, Uniform1i, (GLint, GLint)) X(void, Uniform1f, (GLint, GLfloat)) X(void, Uniform2f, (GLint, GLfloat, GLfloat)) \
  X(void, Uniform3f, (GLint, GLfloat, GLfloat, GLfloat)) X(void, Uniform3i, (GLint, GLint, GLint, GLint)) \
  X(void, UniformMatrix3fv, (GLint, GLsizei, GLboolean, const GLfloat *)) \
  X(void, DrawArrays, (GLenum, GLint, GLsizei)) X(void, DrawElements, (GLenum, GLsizei, GLenum, const void *)) \
  X(void, DrawArraysInstanced, (GLenum, GLint, GLsizei, GLsizei))
static struct {
#define X(r, n, a) r (*n) a;
  GLFNS
#undef X
} gl;

/* ---------------- the context ---------------- */
static int gpu_state;                     /* 0 not tried, 1 drawing, -1 the CPU draws (said why once) */
static int gpu_drew;                      /* (the last render was the GPU's: for LINDEN_STATS) */
static double g_stage[4];                 /* upload, draw, read back, the splats' sort (ms) */
static void gpu_off(const char *why) { fprintf(stderr, "linden: LINDEN_GPU: %s -- the CPU draws\n", why); gpu_state = -1; }

#ifdef __EMSCRIPTEN__
/* the page's canvas for it: made, hidden, the first time (none in a worker, or in node: the CPU draws) */
EM_JS(int, lgl_canvas, (void), {
  if (typeof document === 'undefined') return 0;
  let c = document.getElementById('linden-gl');
  if (!c) { c = document.createElement('canvas'); c.id = 'linden-gl'; c.width = 1; c.height = 1; c.style.display = 'none'; document.body.appendChild(c); }
  return 1;
});
static int gpu_context(void) {
  if (!lgl_canvas()) { gpu_off("no page to make a WebGL context in"); return 0; }
  EmscriptenWebGLContextAttributes at; emscripten_webgl_init_context_attributes(&at);
  at.majorVersion = 2; at.minorVersion = 0; at.alpha = 0; at.depth = 0; at.stencil = 0; at.antialias = 0;
  at.powerPreference = EM_WEBGL_POWER_PREFERENCE_HIGH_PERFORMANCE;
  EMSCRIPTEN_WEBGL_CONTEXT_HANDLE h = emscripten_webgl_create_context("#linden-gl", &at);
  if (h <= 0 || emscripten_webgl_make_context_current(h) != EMSCRIPTEN_RESULT_SUCCESS) { gpu_off("no WebGL 2 context"); return 0; }
  emscripten_webgl_enable_extension(h, "EXT_color_buffer_float");
  emscripten_webgl_enable_extension(h, "EXT_color_buffer_half_float");
  emscripten_webgl_enable_extension(h, "EXT_float_blend");
#define X(r, n, a) gl.n = gl##n;
  GLFNS
#undef X
  return 1;
}
#else
/* EGL, by its numbers (EGL/egl.h, eglext.h) */
typedef void *EGLDisplay, *EGLConfig, *EGLContext, *EGLSurface; typedef int EGLint; typedef unsigned EGLenum, EGLBoolean;
#define EGL_NONE 0x3038
#define EGL_PBUFFER_BIT 0x0001
#define EGL_SURFACE_TYPE 0x3033
#define EGL_RENDERABLE_TYPE 0x3040
#define EGL_OPENGL_ES3_BIT 0x0040
#define EGL_OPENGL_ES_API 0x30A0
#define EGL_CONTEXT_MAJOR_VERSION 0x3098
#define EGL_CONTEXT_MINOR_VERSION 0x30FB
#define EGL_PLATFORM_SURFACELESS_MESA 0x31DD
static int gpu_context(void) {
  void *lib = dlopen("libEGL.so.1", RTLD_NOW | RTLD_LOCAL);
  if (!lib) lib = dlopen("libEGL.so", RTLD_NOW | RTLD_LOCAL);
  if (!lib) { gpu_off("no libEGL"); return 0; }
  void *(*getproc)(const char *) = (void *(*)(const char *))dlsym(lib, "eglGetProcAddress");
  EGLDisplay (*getdisplay)(void *) = (EGLDisplay (*)(void *))dlsym(lib, "eglGetDisplay");
  EGLBoolean (*init)(EGLDisplay, EGLint *, EGLint *) = (EGLBoolean (*)(EGLDisplay, EGLint *, EGLint *))dlsym(lib, "eglInitialize");
  EGLBoolean (*bind)(EGLenum) = (EGLBoolean (*)(EGLenum))dlsym(lib, "eglBindAPI");
  EGLBoolean (*choose)(EGLDisplay, const EGLint *, EGLConfig *, EGLint, EGLint *) = (EGLBoolean (*)(EGLDisplay, const EGLint *, EGLConfig *, EGLint, EGLint *))dlsym(lib, "eglChooseConfig");
  EGLContext (*create)(EGLDisplay, EGLConfig, EGLContext, const EGLint *) = (EGLContext (*)(EGLDisplay, EGLConfig, EGLContext, const EGLint *))dlsym(lib, "eglCreateContext");
  EGLBoolean (*current)(EGLDisplay, EGLSurface, EGLSurface, EGLContext) = (EGLBoolean (*)(EGLDisplay, EGLSurface, EGLSurface, EGLContext))dlsym(lib, "eglMakeCurrent");
  if (!getproc || !getdisplay || !init || !bind || !choose || !create || !current) { gpu_off("libEGL lacks what it needs"); return 0; }
  /* a display with no window: Mesa's surfaceless platform where there is one, else the default display */
  EGLDisplay (*platform)(EGLenum, void *, const EGLint *) = (EGLDisplay (*)(EGLenum, void *, const EGLint *))getproc("eglGetPlatformDisplayEXT");
  EGLDisplay d = platform ? platform(EGL_PLATFORM_SURFACELESS_MESA, NULL, NULL) : NULL;
  EGLint ma, mi;
  if (!d || !init(d, &ma, &mi)) { d = getdisplay(NULL); if (!d || !init(d, &ma, &mi)) { gpu_off("no EGL display"); return 0; } }
  bind(EGL_OPENGL_ES_API);
  EGLint want[] = { EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT, EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_NONE }, n = 0;
  EGLConfig cfg = NULL;
  if (!choose(d, want, &cfg, 1, &n) || !n) { EGLint any[] = { EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT, EGL_NONE }; if (!choose(d, any, &cfg, 1, &n)) n = 0; }
  EGLint cx[] = { EGL_CONTEXT_MAJOR_VERSION, 3, EGL_CONTEXT_MINOR_VERSION, 0, EGL_NONE };
  EGLContext c = create(d, n ? cfg : NULL, NULL, cx);
  if (!c) { gpu_off("no OpenGL ES 3 context"); return 0; }
  if (!current(d, NULL, NULL, c)) { gpu_off("the context cannot be made current without a surface"); return 0; }
#define X(r, n, a) gl.n = (r (*) a)getproc("gl" #n); if (!gl.n) { gpu_off("GL lacks gl" #n); return 0; }
  GLFNS
#undef X
  return 1;
}
#endif

static int gl_has(const char *ext) {
  GLint n = 0; gl.GetIntegerv(GL_NUM_EXTENSIONS, &n);
  for (GLint i = 0; i < n; i++) { const char *e = (const char *)gl.GetStringi(GL_EXTENSIONS, (GLuint)i); if (e && !strcmp(e, ext)) return 1; }
  return 0;
}

/* ---------------- the shaders ---------------- */
#define GLSL_HEAD "#version 300 es\nprecision highp float;\nprecision highp int;\nprecision highp sampler2D;\n"
/* what more than one stage uses: the camera, the sun and its map, the sky, the light field, the fog */
#define GLSL_COMMON \
  "uniform vec3 u_cc, u_cr, u_cu, u_cf; uniform float u_focal, u_w, u_h;\n" \
  "uniform vec3 u_sun, u_sunc, u_zen, u_hor, u_gnd, u_fogc; uniform float u_fog;\n" \
  "uniform sampler2D t_sh; uniform vec3 u_shc, u_shr, u_shu, u_shl; uniform float u_half, u_texel, u_R; uniform int u_SM;\n" \
  "uniform sampler2D t_lf; uniform int u_lf, u_lftw; uniform ivec3 u_lfn; uniform vec3 u_lfo; uniform float u_lfsp;\n" \
  "float shadow_at(vec3 p, vec3 n) {\n" \
  "  vec3 q = p + n * (u_texel * 1.5) - u_shc;\n" \
  "  float fx = (dot(q, u_shr) + u_half) / u_texel - 0.5, fy = (u_half - dot(q, u_shu)) / u_texel - 0.5, d = dot(q, u_shl) + u_texel * 1.5;\n" \
  "  float sm = float(u_SM); if (fx < 0.0 || fy < 0.0 || fx >= sm - 1.0 || fy >= sm - 1.0) return 1.0;\n" \
  "  int ix = int(fx), iy = int(fy); float tx = fx - float(ix), ty = fy - float(iy);\n" \
  "  float dd = 0.5 - d / (2.0 * u_R), lit = 0.0;\n"   /* (the map holds 0.5 - depth / 2R: nearer the sun, less) */ \
  "  for (int j = -1; j <= 1; j++) for (int i = -1; i <= 1; i++) {\n" \
  "    int x = ix + i, y = iy + j;\n" \
  "    if (x < 0 || y < 0 || x + 1 >= u_SM || y + 1 >= u_SM) { lit += 1.0; continue; }\n" \
  "    float a = texelFetch(t_sh, ivec2(x, y), 0).r < dd ? 0.0 : 1.0, b = texelFetch(t_sh, ivec2(x + 1, y), 0).r < dd ? 0.0 : 1.0;\n" \
  "    float c = texelFetch(t_sh, ivec2(x, y + 1), 0).r < dd ? 0.0 : 1.0, e = texelFetch(t_sh, ivec2(x + 1, y + 1), 0).r < dd ? 0.0 : 1.0;\n" \
  "    lit += (a * (1.0 - tx) + b * tx) * (1.0 - ty) + (c * (1.0 - tx) + e * tx) * ty;\n" \
  "  }\n" \
  "  return lit / 9.0;\n" \
  "}\n" \
  "vec3 hemi(vec3 n) { float t = n.y * 0.5 + 0.5; return (u_zen + u_hor) * 0.5 * t + u_gnd * 0.6 * (1.0 - t); }\n" \
  "vec4 lf_at(int i) { return texelFetch(t_lf, ivec2(i % u_lftw, i / u_lftw), 0); }\n" \
  "vec3 lf_irr(vec3 p, vec3 n) {\n" \
  "  vec3 q = (p + n * (u_lfsp * 0.25) - u_lfo) / u_lfsp;\n" \
  "  vec3 f = clamp(q, vec3(0.0), vec3(u_lfn - 1));\n" \
  "  ivec3 i0 = ivec3(f); ivec3 top = max(u_lfn - 2, ivec3(0));\n" \
  "  if (i0.x >= u_lfn.x - 1) i0.x = top.x; if (i0.y >= u_lfn.y - 1) i0.y = top.y; if (i0.z >= u_lfn.z - 1) i0.z = top.z;\n" \
  "  vec3 t = f - vec3(i0);\n" \
  "  float acc[28]; for (int k = 0; k < 28; k++) acc[k] = 0.0; float ws = 0.0;\n" \
  "  for (int k = 0; k < 8; k++) {\n" \
  "    ivec3 dk = ivec3(k & 1, (k >> 1) & 1, (k >> 2) & 1); ivec3 g = min(i0 + dk, u_lfn - 1);\n" \
  "    int pi = (g.z * u_lfn.y + g.y) * u_lfn.x + g.x;\n" \
  "    float w = (dk.x == 1 ? t.x : 1.0 - t.x) * (dk.y == 1 ? t.y : 1.0 - t.y) * (dk.z == 1 ? t.z : 1.0 - t.z);\n" \
  "    vec3 dir = u_lfo + vec3(g) * u_lfsp - p; float dl = length(dir);\n" \
  "    float facing = dl > 1e-4 ? (dot(dir, n) / dl + 1.0) * 0.5 : 1.0;\n" \
  "    w *= facing * facing + 0.05;\n" \
  "    w *= lf_at(pi * 7 + 6).w;\n" \
  "    if (w <= 1e-6) continue;\n" \
  "    for (int c = 0; c < 7; c++) { vec4 v = lf_at(pi * 7 + c) * w; acc[c * 4] += v.x; acc[c * 4 + 1] += v.y; acc[c * 4 + 2] += v.z; acc[c * 4 + 3] += v.w; }\n" \
  "    ws += w;\n" \
  "  }\n" \
  "  if (ws <= 1e-6) return vec3(0.0);\n" \
  "  float b[9] = float[9](1.0, n.y, n.z, n.x, n.x * n.y, n.y * n.z, 3.0 * n.z * n.z - 1.0, n.x * n.z, n.x * n.x - n.y * n.y);\n" \
  "  vec3 r = vec3(0.0); for (int k = 0; k < 9; k++) r += vec3(acc[k], acc[9 + k], acc[18 + k]) * b[k];\n" \
  "  return max(r / ws, vec3(0.0));\n" \
  "}\n" \
  "vec3 fog_over(vec3 c, vec3 q) {\n" \
  "  if (u_fog <= 0.0) return c;\n" \
  "  float dist = length(q), f = exp(-u_fog * dist); vec3 vd = q / max(dist, 1e-6);\n" \
  "  float sw = max(dot(vd, u_sun), 0.0); sw *= sw; sw *= sw; float sunward = sw * sw;\n" \
  "  return c * f + (u_fogc + u_sunc * (sunward * 0.25)) * (1.0 - f);\n" \
  "}\n"
/* a point of the world, where the view puts it: the CPU's pixels (row 0 at the top: the frame's rows are GL's rows),
   and the depth 1 - 2 NEAR / z, so everything past the near plane is drawn and the nearest kept */
#define GLSL_PROJECT \
  "vec4 project(vec3 wp) { vec3 q = wp - u_cc; float x = dot(q, u_cr), y = dot(q, u_cu), z = dot(q, u_cf);\n" \
  "  return vec4(x * 2.0 * u_focal / u_w, -y * 2.0 * u_focal / u_h, z - 0.1, z); }\n"

static const char *VS_MESH = GLSL_HEAD
  "layout(location = 0) in vec3 a_p; layout(location = 1) in vec3 a_n; layout(location = 2) in vec2 a_uv;\n"
  "uniform mat3 u_M, u_N; uniform vec3 u_T; uniform float u_flip;\n"
  "uniform vec3 u_cc, u_cr, u_cu, u_cf; uniform float u_focal, u_w, u_h;\n"
  GLSL_PROJECT
  "out vec3 v_p; out vec3 v_n; out vec2 v_uv;\n"
  "void main() { v_p = u_M * a_p + u_T; v_n = normalize(u_N * a_n) * u_flip; v_uv = a_uv; gl_Position = project(v_p); }\n";
static const char *FS_MESH = GLSL_HEAD GLSL_COMMON
  "in vec3 v_p; in vec3 v_n; in vec2 v_uv;\n"
  "uniform vec3 u_alb, u_emit; uniform float u_spec, u_shin, u_uvs; uniform int u_tex; uniform sampler2D t_tex;\n"
  "uniform sampler2D t_li; uniform int u_nli, u_litw;\n"
  "out vec4 o;\n"
  "void main() {\n"
  "  vec3 q = v_p - u_cc; vec3 vd = normalize(q);\n"
  "  vec3 n = normalize(v_n); if (dot(n, q) > 0.0) n = -n;\n"
  "  vec3 alb = u_alb; if (u_tex == 1) alb *= texture(t_tex, v_uv * u_uvs).rgb;\n"
  "  vec3 diffuse = u_lf == 1 ? lf_irr(v_p, n) : hemi(n), spec = vec3(0.0);\n"
  "  float ndl = dot(n, u_sun);\n"
  "  if (ndl > 0.0) { float s = shadow_at(v_p, n);\n"
  "    if (s > 0.0) { diffuse += u_sunc * (ndl * s);\n"
  "      if (u_spec > 0.0) { vec3 h = normalize(u_sun - vd); float nh = dot(n, h); if (nh > 0.0) spec += u_sunc * (u_spec * pow(nh, u_shin) * ndl * s * (u_shin + 8.0) / 25.0); } } }\n"
  "  for (int i = 0; i < u_nli; i++) {\n"
  "    vec4 a = texelFetch(t_li, ivec2((i * 2) % u_litw, (i * 2) / u_litw), 0), c = texelFetch(t_li, ivec2((i * 2 + 1) % u_litw, (i * 2 + 1) / u_litw), 0);\n"
  "    vec3 d = a.xyz - v_p; float d2 = dot(d, d), r2 = a.w * a.w; if (d2 >= r2) continue;\n"
  "    float dl = sqrt(d2); vec3 ld = d / max(dl, 1e-4); float nl = dot(n, ld); if (nl <= 0.0) continue;\n"
  "    float f = 1.0 - (d2 * d2) / (r2 * r2); float att = f * f / (d2 + 1.0);\n"
  "    diffuse += c.xyz * (nl * att);\n"
  "    if (u_spec > 0.0) { vec3 h = normalize(ld - vd); float nh = dot(n, h); if (nh > 0.0) spec += c.xyz * (u_spec * pow(nh, u_shin) * nl * att * (u_shin + 8.0) / 25.0); }\n"
  "  }\n"
  "  o = vec4(fog_over(alb * diffuse + spec + u_emit, q), 1.0);\n"
  "}\n";
/* a triangle over the whole target (the passes that go pixel by pixel) */
static const char *VS_FULL = GLSL_HEAD
  "void main() { vec2 p = vec2(gl_VertexID == 1 ? 3.0 : -1.0, gl_VertexID == 2 ? 3.0 : -1.0); gl_Position = vec4(p, 0.0, 1.0); }\n";
static const char *FS_SKY = GLSL_HEAD
  "uniform vec3 u_cr, u_cu, u_cf; uniform float u_focal, u_w, u_h;\n"
  "uniform vec3 u_sun, u_sunc, u_zen, u_hor, u_gnd;\n"
  "out vec4 o;\n"
  "void main() {\n"
  "  float vx = (gl_FragCoord.x - u_w * 0.5) / u_focal, vy = (u_h * 0.5 - gl_FragCoord.y) / u_focal;\n"
  "  vec3 d = normalize(u_cf + u_cr * vx + u_cu * vy); vec3 c;\n"
  "  if (d.y >= 0.0) { float t = sqrt(clamp(d.y, 0.0, 1.0)); c = u_hor * (1.0 - t) + u_zen * t; }\n"
  "  else { float t = clamp(-d.y * 4.0, 0.0, 1.0); c = u_hor * (1.0 - t) + u_gnd * t; }\n"
  "  float s = dot(d, u_sun);\n"
  "  if (s > 0.0) { float s2 = s * s, s4 = s2 * s2, s8 = s4 * s4, s64 = s8 * s8; s64 *= s64; s64 *= s64;\n"
  "    c += u_sunc * (s64 * 0.6 + s8 * 0.15); if (s > 0.9995) c += u_sunc * 8.0; }\n"
  "  o = vec4(c, 1.0);\n"
  "}\n";
static const char *VS_SHADOW = GLSL_HEAD
  "layout(location = 0) in vec3 a_p;\n"
  "uniform mat3 u_M; uniform vec3 u_T; uniform vec3 u_shc, u_shr, u_shu, u_shl; uniform float u_half, u_R;\n"
  "void main() { vec3 q = u_M * a_p + u_T - u_shc; gl_Position = vec4(dot(q, u_shr) / u_half, -dot(q, u_shu) / u_half, -dot(q, u_shl) / u_R, 1.0); }\n";
static const char *FS_NONE = GLSL_HEAD "out vec4 o; void main() { o = vec4(0.0); }\n";
/* a splat: 8 texels of t_sp (p op | cov xx xy xz yy | cov yz zz baked - | n | alb | w0-3 or irr | w4-7 | w8) */
static const char *VS_SPLAT = GLSL_HEAD GLSL_COMMON
  "layout(location = 0) in vec2 a_c; layout(location = 1) in uint a_i;\n"
  "uniform sampler2D t_sp; uniform int u_sprow; uniform float u_cx, u_cy;\n"
  "uniform sampler2D t_un;\n"
  "uniform sampler2D t_li; uniform int u_nli, u_litw;\n"
  "vec3 lamps(vec3 p, vec3 n, bool two) {\n"   /* (splat_lamps) */
  "  vec3 e = vec3(0.0);\n"
  "  for (int i = 0; i < u_nli; i++) {\n"
  "    vec4 a = texelFetch(t_li, ivec2((i * 2) % u_litw, (i * 2) / u_litw), 0), c = texelFetch(t_li, ivec2((i * 2 + 1) % u_litw, (i * 2 + 1) / u_litw), 0);\n"
  "    vec3 d = a.xyz - p; float d2 = dot(d, d), r2 = a.w * a.w; if (d2 >= r2) continue;\n"
  "    float nl = dot(n, d) / max(sqrt(d2), 1e-4); if (two) nl = abs(nl); if (nl <= 0.0) continue;\n"
  "    float f = 1.0 - (d2 * d2) / (r2 * r2); e += c.rgb * (nl * f * f / (d2 + 1.0));\n"
  "  }\n"
  "  return e;\n"
  "}\n"
  "flat out vec3 v_conic; flat out vec2 v_ctr; flat out vec4 v_col;\n"
  "float untone(float c) { float k = c * 1024.0; if (!(k > 0.0)) return 0.0; if (k >= 1024.0) return texelFetch(t_un, ivec2(1024, 0), 0).r;\n"
  "  int i = int(k); float t = k - float(i); float a = texelFetch(t_un, ivec2(i, 0), 0).r; return a + (texelFetch(t_un, ivec2(i + 1, 0), 0).r - a) * t; }\n"
  "void main() {\n"
  "  gl_Position = vec4(2.0, 2.0, 2.0, 1.0); v_conic = vec3(0.0); v_ctr = vec2(0.0); v_col = vec4(0.0);\n"
  "  int i = int(a_i); ivec2 b = ivec2((i % u_sprow) * 8, i / u_sprow);\n"
  "  vec4 t0 = texelFetch(t_sp, b, 0), t1 = texelFetch(t_sp, b + ivec2(1, 0), 0), t2 = texelFetch(t_sp, b + ivec2(2, 0), 0);\n"
  "  vec3 p = t0.xyz; float op = t0.w;\n"
  "  vec3 q = p - u_cc; float tz = dot(q, u_cf); if (tz < 0.2) return;\n"
  "  float tx = dot(q, u_cr), ty = dot(q, u_cu), iz = 1.0 / tz;\n"
  "  float px = u_cx + tx * u_focal * iz, py = u_cy - ty * u_focal * iz;\n"
  "  float lx = 1.3 * u_cx / u_focal, ly = 1.3 * u_cy / u_focal;\n"
  "  float ux = clamp(tx * iz, -lx, lx) * tz, uy = clamp(ty * iz, -ly, ly) * tz;\n"
  "  float j00 = u_focal * iz, j02 = -u_focal * ux * iz * iz, j11 = -u_focal * iz, j12 = u_focal * uy * iz * iz;\n"
  "  vec3 T0 = u_cr * j00 + u_cf * j02, T1 = u_cu * j11 + u_cf * j12;\n"
  "  mat3 C = mat3(t1.x, t1.y, t1.z, t1.y, t1.w, t2.x, t1.z, t2.x, t2.y);\n"
  "  vec3 c0 = C * T0, c1 = C * T1;\n"
  "  float a = dot(T0, c0) + 0.3, bb = dot(T0, c1), d = dot(T1, c1) + 0.3, det = a * d - bb * bb;\n"
  "  if (!(det > 1e-12)) return;\n"
  "  float m2 = 2.0 * log(255.0 * op); if (!(m2 > 0.0)) return;\n"
  "  float kr = m2 < 9.0 ? sqrt(m2) : 3.0, rx = kr * sqrt(a), ry = kr * sqrt(d);\n"
  "  if (px + rx < 0.0 || py + ry < 0.0 || px - rx >= u_w || py - ry >= u_h) return;\n"
  "  float id = 1.0 / det; v_conic = vec3(d * id, -bb * id, a * id); v_ctr = vec2(px, py);\n"
  "  vec4 t3 = texelFetch(t_sp, b + ivec2(3, 0), 0), t4 = texelFetch(t_sp, b + ivec2(4, 0), 0), t5 = texelFetch(t_sp, b + ivec2(5, 0), 0);\n"
  "  vec3 col;\n"
  "  if (t2.z > 0.5) {\n"   /* (baked: the light it was seen in, from where it is seen) */
  "    vec4 t6 = texelFetch(t_sp, b + ivec2(6, 0), 0), t7 = texelFetch(t_sp, b + ivec2(7, 0), 0); vec3 vd = q / sqrt(max(dot(q, q), 1e-12));\n"
  "    vec3 seen = vec3(t4.x + dot(t5.xyz, vd), t4.y + dot(vec3(t5.w, t6.xy), vd), t4.z + dot(vec3(t6.zw, t7.x), vd));\n"
  "    col = vec3(untone(seen.x), untone(seen.y), untone(seen.z));\n"
  "    if (u_nli > 0) col += max(seen, vec3(0.0)) * lamps(p, t3.xyz, true);\n"
  "  } else {\n"
  "    vec3 n = t3.xyz, irr = u_lf == 1 ? t5.xyz : hemi(n);\n"
  "    float ndl = dot(n, u_sun); if (ndl > 0.0) irr += u_sunc * (ndl * shadow_at(p, n));\n"
  "    irr += lamps(p, n, false);\n"
  "    col = fog_over(t4.xyz * irr, q);\n"
  "  }\n"
  "  v_col = vec4(col, op);\n"
  "  float x0 = max(0.0, floor(px - rx)), x1 = min(u_w - 1.0, floor(px + rx)) + 1.0, y0 = max(0.0, floor(py - ry)), y1 = min(u_h - 1.0, floor(py + ry)) + 1.0;\n"
  "  vec2 at = vec2(a_c.x < 0.0 ? x0 : x1, a_c.y < 0.0 ? y0 : y1);\n"
  "  gl_Position = vec4(at.x / u_w * 2.0 - 1.0, at.y / u_h * 2.0 - 1.0, 1.0 - 0.1 / tz, 1.0);\n"
  "}\n";
static const char *FS_SPLAT = GLSL_HEAD
  "flat in vec3 v_conic; flat in vec2 v_ctr; flat in vec4 v_col;\n"
  "out vec4 o;\n"
  "void main() {\n"
  "  float dx = gl_FragCoord.x - v_ctr.x, dy = gl_FragCoord.y - v_ctr.y;\n"
  "  float pw = -0.5 * v_conic.z * dy * dy + dx * (-0.5 * v_conic.x * dx - v_conic.y * dy);\n"
  "  if (pw < -5.6) discard;\n"
  "  float al = min(v_col.w * exp(min(pw, 0.0)), 0.99); if (al < 1.0 / 255.0) discard;\n"
  "  o = vec4(v_col.rgb * al, al);\n"
  "}\n";
/* bloom: the excess over white, 4 x 4 pixels a texel; then the blur, 7 taps 2 apart, each way */
static const char *FS_DOWN = GLSL_HEAD
  "uniform sampler2D t_in; uniform int u_iw, u_ih; out vec4 o;\n"
  "void main() { ivec2 c = ivec2(gl_FragCoord.xy); vec3 s = vec3(0.0);\n"
  "  for (int j = 0; j < 4; j++) for (int i = 0; i < 4; i++) {\n"
  "    vec3 p = texelFetch(t_in, ivec2(min(c.x * 4 + i, u_iw - 1), min(c.y * 4 + j, u_ih - 1)), 0).rgb;\n"
  "    float l = max(p.r, max(p.g, p.b)); s += p * (l > 1.0 ? (l - 1.0) / l : 0.0); }\n"
  "  o = vec4(s / 16.0, 1.0); }\n";
static const char *FS_BLUR = GLSL_HEAD
  "uniform sampler2D t_in; uniform int u_iw, u_ih; uniform ivec3 u_dir; out vec4 o;\n"
  "const float GK[7] = float[7](0.0702, 0.1311, 0.1907, 0.2160, 0.1907, 0.1311, 0.0702);\n"
  "void main() { ivec2 c = ivec2(gl_FragCoord.xy); vec3 s = vec3(0.0);\n"
  "  for (int k = -3; k <= 3; k++) { ivec2 p = clamp(c + u_dir.xy * (k * 2), ivec2(0), ivec2(u_iw - 1, u_ih - 1)); s += texelFetch(t_in, p, 0).rgb * GK[k + 3]; }\n"
  "  o = vec4(s, 1.0); }\n";
/* the tone curve: the CPU's own table (t_tone), the bloom laid over as the CPU lays it */
static const char *FS_TONE = GLSL_HEAD
  "uniform sampler2D t_in, t_bl, t_tone; uniform int u_bw, u_bh; uniform float u_exp, u_bloom; out vec4 o;\n"
  "float tone(float v) { float k = v * u_exp * 256.0; int i = !(k > 0.0) ? 0 : k >= 4096.0 ? 4096 : int(k); return texelFetch(t_tone, ivec2(i % 64, i / 64), 0).r; }\n"
  "void main() { ivec2 c = ivec2(gl_FragCoord.xy); vec3 p = texelFetch(t_in, c, 0).rgb;\n"
  "  if (u_bloom > 0.0 && u_bw > 0) {\n"
  "    float fx = (float(c.x) + 0.5) / 4.0 - 0.5, fy = (float(c.y) + 0.5) / 4.0 - 0.5; int x0 = int(floor(fx)), y0 = int(floor(fy));\n"
  "    float tx = fx - float(x0), ty = fy - float(y0); int x1 = x0 + 1, y1 = y0 + 1;\n"
  "    x0 = clamp(x0, 0, u_bw - 1); x1 = min(x1, u_bw - 1); y0 = clamp(y0, 0, u_bh - 1); y1 = min(y1, u_bh - 1);\n"
  "    vec3 a = texelFetch(t_bl, ivec2(x0, y0), 0).rgb, b = texelFetch(t_bl, ivec2(x1, y0), 0).rgb, cc = texelFetch(t_bl, ivec2(x0, y1), 0).rgb, d = texelFetch(t_bl, ivec2(x1, y1), 0).rgb;\n"
  "    p += u_bloom * ((a * (1.0 - tx) + b * tx) * (1.0 - ty) + (cc * (1.0 - tx) + d * tx) * ty); }\n"
  "  o = vec4(tone(p.r), tone(p.g), tone(p.b), 1.0); }\n";

static GLuint gl_shader(GLenum kind, const char *src, const char *name) {
  GLuint s = gl.CreateShader(kind); gl.ShaderSource(s, 1, &src, NULL); gl.CompileShader(s);
  GLint ok = 0; gl.GetShaderiv(s, GL_COMPILE_STATUS, &ok);
  if (!ok) {
    GLint n = 0; gl.GetShaderiv(s, GL_INFO_LOG_LENGTH, &n); char *log = malloc((size_t)n + 1);
    if (log) { gl.GetShaderInfoLog(s, n, NULL, log); log[n] = 0; fprintf(stderr, "linden: LINDEN_GPU: the %s shader: %s\n", name, log); free(log); }
    return 0;
  }
  return s;
}
static GLuint gl_program(const char *vs, const char *fs, const char *name) {
  GLuint v = gl_shader(GL_VERTEX_SHADER, vs, name), f = gl_shader(GL_FRAGMENT_SHADER, fs, name);
  if (!v || !f) return 0;
  GLuint p = gl.CreateProgram(); gl.AttachShader(p, v); gl.AttachShader(p, f); gl.LinkProgram(p);
  gl.DeleteShader(v); gl.DeleteShader(f);
  GLint ok = 0; gl.GetProgramiv(p, GL_LINK_STATUS, &ok);
  if (!ok) {
    GLint n = 0; gl.GetProgramiv(p, GL_INFO_LOG_LENGTH, &n); char *log = malloc((size_t)n + 1);
    if (log) { gl.GetProgramInfoLog(p, n, NULL, log); log[n] = 0; fprintf(stderr, "linden: LINDEN_GPU: the %s program: %s\n", name, log); free(log); }
    return 0;
  }
  return p;
}
/* a uniform's place, by its name: looked up once a program and kept (the names are the shaders' literals) */
typedef struct { GLuint p; const char *n; GLint at; } ULoc;
static ULoc *uloc; static int nuloc, culoc;
static GLint U(GLuint p, const char *n) {
  for (int i = 0; i < nuloc; i++) if (uloc[i].p == p && uloc[i].n == n) return uloc[i].at;
  if (nuloc == culoc) { int c = culoc ? culoc * 2 : 64; ULoc *q = realloc(uloc, sizeof *q * (size_t)c); if (!q) return gl.GetUniformLocation(p, n); uloc = q; culoc = c; }
  uloc[nuloc].p = p; uloc[nuloc].n = n; uloc[nuloc].at = gl.GetUniformLocation(p, n);
  return uloc[nuloc++].at;
}

/* ---------------- what the GPU holds ---------------- */
static struct {
  GLuint p_mesh, p_sky, p_shadow, p_splat, p_down, p_blur, p_tone;
  GLuint vao_none, vao_quad, quad_vb, inst_vb;
  int maxtex, hdr_fmt;                                   /* the largest texture a side; the HDR target's format */
  /* the meshes: a vertex array each (positions, normals, uvs) and its indices */
  GLuint *m_vao, *m_vb, *m_ib; int nm; unsigned m_gen;
  GLuint *t_tex; int nt; unsigned t_gen;                 /* the textures (mipmapped as the CPU's levels) */
  GLuint lf_tex; int lf_tw; unsigned lf_gen;             /* the light field: 7 texels a probe */
  GLuint sp_tex; int sp_row, sp_n; int *sp_off; int nsp_off; unsigned sp_gen, sp_lit; int sp_ok;   /* every cloud's splats */
  GLuint li_tex; int li_tw;                              /* the frame's lights: 2 texels each */
  GLuint tone_tex, untone_tex;
  /* the targets: the sun's map; the view (HDR colour and depth); bloom's two; the bytes read back */
  GLuint sh_tex, sh_fb; int sh_sm;
  GLuint hdr_tex, dep_tex, hdr_fb, bl_tex[2], bl_fb[2], out_tex, out_fb; int tw, th;
  uint8_t *px; size_t cpx;
  uint32_t *ord; size_t cord;                            /* the splats' order, far to near */
} G;

static void gl_tex_params(GLint minf, GLint magf, GLint wrap) {
  gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, minf); gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, magf);
  gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, wrap); gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, wrap);
}
/* a texture of RGBA floats holding n texels in rows of tw (as many rows as it takes): data is n * 4 floats */
static int gl_float_rows(GLuint *tex, const float *data, size_t n, int tw) {
  size_t rows = (n + (size_t)tw - 1) / (size_t)tw; if (!rows) rows = 1;
  if (rows > (size_t)G.maxtex) return 0;
  float *buf = calloc(rows * (size_t)tw * 4, sizeof *buf); if (!buf) return 0;
  if (data) memcpy(buf, data, sizeof *buf * 4 * n);
  if (!*tex) gl.GenTextures(1, tex);
  gl.BindTexture(GL_TEXTURE_2D, *tex); gl_tex_params(GL_NEAREST, GL_NEAREST, GL_CLAMP_TO_EDGE);
  gl.TexImage2D(GL_TEXTURE_2D, 0, GL_RGBA32F, tw, (GLsizei)rows, 0, GL_RGBA, GL_FLOAT, buf);
  free(buf); return 1;
}

static int gpu_init(void) {
  if (!gpu_context()) return 0;
  /* a target of floats to render into: RGBA32F where it can be rendered and blended, else half floats */
  int f32 = gl_has("GL_EXT_color_buffer_float") || gl_has("EXT_color_buffer_float");
  int blend32 = gl_has("GL_EXT_float_blend") || gl_has("EXT_float_blend");
  int f16 = f32 || gl_has("GL_EXT_color_buffer_half_float") || gl_has("EXT_color_buffer_half_float");
  if (!f16) { gpu_off("no float render targets (EXT_color_buffer_float)"); return 0; }
  G.hdr_fmt = f32 && blend32 ? GL_RGBA32F : GL_RGBA16F;
  gl.GetIntegerv(GL_MAX_TEXTURE_SIZE, &G.maxtex);
  G.p_mesh = gl_program(VS_MESH, FS_MESH, "mesh"); G.p_sky = gl_program(VS_FULL, FS_SKY, "sky");
  G.p_shadow = gl_program(VS_SHADOW, FS_NONE, "shadow"); G.p_splat = gl_program(VS_SPLAT, FS_SPLAT, "splat");
  G.p_down = gl_program(VS_FULL, FS_DOWN, "bloom"); G.p_blur = gl_program(VS_FULL, FS_BLUR, "blur"); G.p_tone = gl_program(VS_FULL, FS_TONE, "tone");
  if (!G.p_mesh || !G.p_sky || !G.p_shadow || !G.p_splat || !G.p_down || !G.p_blur || !G.p_tone) { gpu_off("a shader did not compile"); return 0; }
  gl.GenVertexArrays(1, &G.vao_none);
  /* the splats' quad (four corners) and their order (a number an instance) */
  static const float corners[8] = { -1, -1, 1, -1, -1, 1, 1, 1 };
  gl.GenVertexArrays(1, &G.vao_quad); gl.BindVertexArray(G.vao_quad);
  gl.GenBuffers(1, &G.quad_vb); gl.BindBuffer(GL_ARRAY_BUFFER, G.quad_vb); gl.BufferData(GL_ARRAY_BUFFER, sizeof corners, corners, GL_STATIC_DRAW);
  gl.EnableVertexAttribArray(0); gl.VertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, 0);
  gl.GenBuffers(1, &G.inst_vb); gl.BindBuffer(GL_ARRAY_BUFFER, G.inst_vb);
  gl.EnableVertexAttribArray(1); gl.VertexAttribIPointer(1, 1, GL_UNSIGNED_INT, 0, 0); gl.VertexAttribDivisor(1, 1);
  gl.BindVertexArray(0);
  /* the tone curve, and its inverse for the packs' splats: the CPU's own tables */
  tone_init(); untone_init();
  gl.PixelStorei(GL_UNPACK_ALIGNMENT, 1); gl.PixelStorei(GL_PACK_ALIGNMENT, 4);
  gl.GenTextures(1, &G.tone_tex); gl.BindTexture(GL_TEXTURE_2D, G.tone_tex); gl_tex_params(GL_NEAREST, GL_NEAREST, GL_CLAMP_TO_EDGE);
  {                                                      /* (in rows of 64: a texture's side may be no more than 4096) */
    int rows = (TONE_N + 1 + 63) / 64; uint8_t *t = calloc((size_t)rows * 64, 1); if (!t) { gpu_off("no memory"); return 0; }
    memcpy(t, tone, TONE_N + 1); gl.TexImage2D(GL_TEXTURE_2D, 0, GL_R8, 64, rows, 0, GL_RED, GL_UNSIGNED_BYTE, t); free(t);
  }
  gl.GenTextures(1, &G.untone_tex); gl.BindTexture(GL_TEXTURE_2D, G.untone_tex); gl_tex_params(GL_NEAREST, GL_NEAREST, GL_CLAMP_TO_EDGE);
  gl.TexImage2D(GL_TEXTURE_2D, 0, GL_R32F, UNTONE_N + 2, 1, 0, GL_RED, GL_FLOAT, untone_tab);
  fprintf(stderr, "linden: LINDEN_GPU: %s, %s (HDR in %s)\n", (const char *)gl.GetString(GL_RENDERER), (const char *)gl.GetString(GL_VERSION),
          G.hdr_fmt == GL_RGBA32F ? "32-bit floats" : "16-bit floats");
  return 1;
}

static void gpu_upload_meshes(void) {
  if (G.nm && G.m_gen == mesh_gen) return;
  for (int i = 0; i < G.nm; i++) { gl.DeleteBuffers(1, &G.m_vb[i]); gl.DeleteBuffers(1, &G.m_ib[i]); }
  free(G.m_vao); free(G.m_vb); free(G.m_ib);
  G.nm = nmeshes; G.m_gen = mesh_gen;
  G.m_vao = calloc((size_t)G.nm + 1, sizeof *G.m_vao); G.m_vb = calloc((size_t)G.nm + 1, sizeof *G.m_vb); G.m_ib = calloc((size_t)G.nm + 1, sizeof *G.m_ib);
  if (!G.m_vao || !G.m_vb || !G.m_ib) { G.nm = 0; return; }
  for (int i = 0; i < G.nm; i++) {
    const Mesh *m = &meshes[i]; if (!m->v || !m->ni) continue;
    gl.GenVertexArrays(1, &G.m_vao[i]); gl.BindVertexArray(G.m_vao[i]);
    gl.GenBuffers(1, &G.m_vb[i]); gl.BindBuffer(GL_ARRAY_BUFFER, G.m_vb[i]);
    gl.BufferData(GL_ARRAY_BUFFER, (GLsizeiptr)(sizeof *m->v * 8 * (size_t)m->nv), m->v, GL_STATIC_DRAW);
    for (int a = 0; a < 3; a++) { gl.EnableVertexAttribArray((GLuint)a); gl.VertexAttribPointer((GLuint)a, a == 2 ? 2 : 3, GL_FLOAT, GL_FALSE, 32, (const void *)(size_t)(a * 12)); }
    gl.GenBuffers(1, &G.m_ib[i]); gl.BindBuffer(GL_ELEMENT_ARRAY_BUFFER, G.m_ib[i]);
    gl.BufferData(GL_ELEMENT_ARRAY_BUFFER, (GLsizeiptr)(sizeof *m->ix * (size_t)m->ni), m->ix, GL_STATIC_DRAW);
  }
  gl.BindVertexArray(0);
}
static void gpu_upload_textures(void) {
  if (G.nt == ntexs && G.t_gen == tex_gen) return;
  if (G.nt) gl.DeleteTextures(G.nt, G.t_tex);
  free(G.t_tex); G.nt = ntexs; G.t_gen = tex_gen;
  G.t_tex = calloc((size_t)G.nt + 1, sizeof *G.t_tex); if (!G.t_tex) { G.nt = 0; return; }
  for (int i = 0; i < G.nt; i++) {
    const Texture *t = &texs[i]; if (!t->nlev) continue;
    gl.GenTextures(1, &G.t_tex[i]); gl.BindTexture(GL_TEXTURE_2D, G.t_tex[i]);
    gl_tex_params(GL_LINEAR_MIPMAP_NEAREST, GL_LINEAR, GL_REPEAT);
    gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, t->nlev - 1);
    int w = t->w, h = t->h;
    for (int l = 0; l < t->nlev; l++) {
      /* (RGB floats, given as RGBA half floats' source: filterable everywhere WebGL 2 is) */
      float *q = malloc(sizeof *q * 4 * (size_t)w * h); if (!q) break;
      for (int k = 0; k < w * h; k++) { q[k * 4] = t->lev[l][k * 3]; q[k * 4 + 1] = t->lev[l][k * 3 + 1]; q[k * 4 + 2] = t->lev[l][k * 3 + 2]; q[k * 4 + 3] = 1; }
      gl.TexImage2D(GL_TEXTURE_2D, l, GL_RGBA16F, w, h, 0, GL_RGBA, GL_FLOAT, q); free(q);
      w = w > 1 ? w / 2 : 1; h = h > 1 ? h / 2 : 1;
    }
  }
}
static void gpu_upload_lf(void) {
  if (!lf.on || G.lf_gen == lf_gen) return;
  size_t n = (size_t)lf.nx * lf.ny * lf.nz;
  float *d = malloc(sizeof *d * 28 * n); if (!d) return;
  for (size_t i = 0; i < n; i++) { memcpy(d + i * 28, lf.c + i * 27, sizeof *d * 27); d[i * 28 + 27] = lf.valid[i]; }
  G.lf_tw = G.maxtex; if ((size_t)G.lf_tw > n * 7) G.lf_tw = (int)(n * 7);
  if (gl_float_rows(&G.lf_tex, d, n * 7, G.lf_tw)) G.lf_gen = lf_gen;
  free(d);
}
/* every cloud, in one texture (8 texels a splat), each at its offset; again when one is given, or lit again */
static void gpu_upload_splats(void) {
  int relit = 0;
  for (int i = 0; i < nclouds; i++) {
    Cloud *c = &clouds[i];
    if (c->s && c->n && lf.on && !c->baked && c->lit != lf_gen) { par_for((c->n + SCHUNK - 1) / SCHUNK, splat_light, c); c->lit = lf_gen; relit = 1; }
  }
  if (G.sp_ok && G.sp_gen == cloud_gen && !relit) return;
  G.sp_gen = cloud_gen; G.sp_ok = 0;
  free(G.sp_off); G.sp_off = calloc((size_t)nclouds + 1, sizeof *G.sp_off); G.nsp_off = nclouds;
  if (!G.sp_off) return;
  size_t total = 0;
  for (int i = 0; i < nclouds; i++) { G.sp_off[i] = (int)total; if (clouds[i].s) total += (size_t)clouds[i].n; }
  if (total > 0xffffffffu) { gpu_off("more splats than a 32-bit number counts"); return; }
  G.sp_n = (int)total;
  float *d = calloc((total ? total : 1) * 32, sizeof *d); if (!d) return;
  for (int i = 0; i < nclouds; i++) {
    const Cloud *c = &clouds[i]; if (!c->s) continue;
    for (int k = 0; k < c->n; k++) {
      const Splat *s = &c->s[k]; float *o = d + ((size_t)G.sp_off[i] + (size_t)k) * 32;
      o[0] = s->p.x; o[1] = s->p.y; o[2] = s->p.z; o[3] = s->op;
      memcpy(o + 4, s->cov, sizeof s->cov); o[10] = c->baked ? 1.0f : 0.0f;
      o[12] = s->n.x; o[13] = s->n.y; o[14] = s->n.z;
      o[16] = s->alb.x; o[17] = s->alb.y; o[18] = s->alb.z;
      if (c->baked && c->w) memcpy(o + 20, c->w + (size_t)k * 9, sizeof *o * 9);
      else { o[20] = s->irr.x; o[21] = s->irr.y; o[22] = s->irr.z; }
    }
  }
  G.sp_row = G.maxtex / 8;
  if (gl_float_rows(&G.sp_tex, d, total * 8, G.sp_row * 8)) G.sp_ok = 1;
  else gpu_off("the splats need a texture larger than this GPU's");
  free(d);
}

static void gl_target(GLuint *tex, GLenum ifmt, GLenum fmt, GLenum type, int w, int h) {
  if (!*tex) gl.GenTextures(1, tex);
  gl.BindTexture(GL_TEXTURE_2D, *tex); gl_tex_params(GL_NEAREST, GL_NEAREST, GL_CLAMP_TO_EDGE);
  gl.TexImage2D(GL_TEXTURE_2D, 0, (GLint)ifmt, w, h, 0, fmt, type, NULL);
}
static int gl_fb(GLuint *fb, GLuint color, GLuint depth) {
  if (!*fb) gl.GenFramebuffers(1, fb);
  gl.BindFramebuffer(GL_FRAMEBUFFER, *fb);
  gl.FramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, color, 0);
  gl.FramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, depth, 0);
  return gl.CheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
}
static int gpu_targets(int w, int h) {
  if (G.sh_sm != SM) {
    gl_target(&G.sh_tex, GL_DEPTH_COMPONENT32F, GL_DEPTH_COMPONENT, GL_FLOAT, SM, SM);
    if (!gl_fb(&G.sh_fb, 0, G.sh_tex)) { gpu_off("the sun's map cannot be drawn into"); return 0; }
    G.sh_sm = SM;
  }
  if (G.tw == w && G.th == h) return 1;
  int bw = (w + 3) / 4, bh = (h + 3) / 4;
  gl_target(&G.hdr_tex, (GLenum)G.hdr_fmt, GL_RGBA, GL_FLOAT, w, h);
  gl_target(&G.dep_tex, GL_DEPTH_COMPONENT32F, GL_DEPTH_COMPONENT, GL_FLOAT, w, h);
  for (int i = 0; i < 2; i++) gl_target(&G.bl_tex[i], (GLenum)G.hdr_fmt, GL_RGBA, GL_FLOAT, bw, bh);
  gl_target(&G.out_tex, GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE, w, h);
  if (!gl_fb(&G.hdr_fb, G.hdr_tex, G.dep_tex) || !gl_fb(&G.bl_fb[0], G.bl_tex[0], 0) || !gl_fb(&G.bl_fb[1], G.bl_tex[1], 0) || !gl_fb(&G.out_fb, G.out_tex, 0)) {
    gpu_off("a target cannot be drawn into"); return 0;
  }
  G.tw = w; G.th = h;
  return 1;
}

/* (the sun's map holds depth along the sun as 0.5 - d / 2R: R past anything a scene holds, as precise as it needs) */
#define GPU_SUN_R 4096.0f
/* the uniforms every pass that lights shares */
static void gl_common(GLuint p) {
  gl.Uniform3f(U(p, "u_cc"), cam.c.x, cam.c.y, cam.c.z); gl.Uniform3f(U(p, "u_cr"), cam.r.x, cam.r.y, cam.r.z);
  gl.Uniform3f(U(p, "u_cu"), cam.u.x, cam.u.y, cam.u.z); gl.Uniform3f(U(p, "u_cf"), cam.f.x, cam.f.y, cam.f.z);
  gl.Uniform1f(U(p, "u_focal"), cam.focal); gl.Uniform1f(U(p, "u_w"), (float)cam.w); gl.Uniform1f(U(p, "u_h"), (float)cam.h);
  gl.Uniform3f(U(p, "u_sun"), view.sun_dir.x, view.sun_dir.y, view.sun_dir.z); gl.Uniform3f(U(p, "u_sunc"), view.sun_col.x, view.sun_col.y, view.sun_col.z);
  gl.Uniform3f(U(p, "u_zen"), view.zenith.x, view.zenith.y, view.zenith.z); gl.Uniform3f(U(p, "u_hor"), view.horizon.x, view.horizon.y, view.horizon.z);
  gl.Uniform3f(U(p, "u_gnd"), view.ground.x, view.ground.y, view.ground.z);
  gl.Uniform1f(U(p, "u_fog"), view.fog); gl.Uniform3f(U(p, "u_fogc"), view.fog_col.x, view.fog_col.y, view.fog_col.z);
  gl.Uniform3f(U(p, "u_shc"), sh.c.x, sh.c.y, sh.c.z); gl.Uniform3f(U(p, "u_shr"), sh.r.x, sh.r.y, sh.r.z);
  gl.Uniform3f(U(p, "u_shu"), sh.u.x, sh.u.y, sh.u.z); gl.Uniform3f(U(p, "u_shl"), sh.l.x, sh.l.y, sh.l.z);
  gl.Uniform1f(U(p, "u_half"), sh.half); gl.Uniform1f(U(p, "u_texel"), sh.texel); gl.Uniform1f(U(p, "u_R"), GPU_SUN_R); gl.Uniform1i(U(p, "u_SM"), SM);
  gl.ActiveTexture(GL_TEXTURE0 + 1); gl.BindTexture(GL_TEXTURE_2D, G.sh_tex); gl.Uniform1i(U(p, "t_sh"), 1);
  int on = lf.on && G.lf_gen == lf_gen;
  gl.Uniform1i(U(p, "u_lf"), on);
  gl.ActiveTexture(GL_TEXTURE0 + 2); gl.BindTexture(GL_TEXTURE_2D, on ? G.lf_tex : 0); gl.Uniform1i(U(p, "t_lf"), 2);
  if (on) {
    gl.Uniform1i(U(p, "u_lftw"), G.lf_tw); gl.Uniform3i(U(p, "u_lfn"), lf.nx, lf.ny, lf.nz);
    gl.Uniform3f(U(p, "u_lfo"), lf.o.x, lf.o.y, lf.o.z); gl.Uniform1f(U(p, "u_lfsp"), lf.sp);
  }
}
/* a draw's map, as the shaders take it: M (rows, transposed by GL), its normals' map (the CPU's cofactors), T */
static int gl_draw_map(GLuint p, const Draw *dr, float *det_out) {
  const float *M = dr->m;
  float a = M[0], b = M[1], c = M[2], e = M[4], f = M[5], g = M[6], h = M[8], i = M[9], j = M[10];
  float det = a * (f * j - g * i) - b * (e * j - g * h) + c * (e * i - f * h);
  if (fabsf(det) < 1e-20f) return 0;
  float rows[9] = { M[0], M[1], M[2], M[4], M[5], M[6], M[8], M[9], M[10] };
  float N[9] = { (f * j - g * i), -(e * j - g * h), (e * i - f * h), -(b * j - c * i), (a * j - c * h), -(a * i - b * h), (b * g - c * f), -(a * g - c * e), (a * f - b * e) };
  gl.UniformMatrix3fv(U(p, "u_M"), 1, GL_TRUE, rows); gl.Uniform3f(U(p, "u_T"), M[3], M[7], M[11]);
  GLint nl = U(p, "u_N"); if (nl >= 0) gl.UniformMatrix3fv(nl, 1, GL_FALSE, N);
  GLint fl = U(p, "u_flip"); if (fl >= 0) gl.Uniform1f(fl, det < 0 ? -1.0f : 1.0f);
  *det_out = det;
  return 1;
}

/* the splats seen, far to near: their numbers in G.ord (the CPU's sort, read backwards).  A job a chunk in view:
   each counts its splats ahead of the camera, then writes their keys where the jobs before it end. */
typedef struct { int cloud, k0, at; } GJob;
static GJob *gj; static int ngj, cgj;
static int gpu_seen(const Splat *s, float *tz) { *tz = vdot(vsub(s->p, cam.c), cam.f); return !(*tz < 0.2f || s->op * 255.0f <= 1.0f); }
static void gpu_count(void *ctx, int j) {
  (void)ctx;
  const Cloud *c = &clouds[gj[j].cloud];
  int k1 = gj[j].k0 + SCHUNK < c->n ? gj[j].k0 + SCHUNK : c->n, m = 0; float tz;
  for (int k = gj[j].k0; k < k1; k++) m += gpu_seen(&c->s[k], &tz);
  gj[j].at = m;
}
static void gpu_keys(void *ctx, int j) {
  (void)ctx;
  const Cloud *c = &clouds[gj[j].cloud];
  int k1 = gj[j].k0 + SCHUNK < c->n ? gj[j].k0 + SCHUNK : c->n, at = gj[j].at; float tz;
  for (int k = gj[j].k0; k < k1; k++) {
    if (!gpu_seen(&c->s[k], &tz)) continue;
    uint32_t zb; memcpy(&zb, &tz, 4);
    sk_a[at++] = (uint64_t)zb << 32 | (uint32_t)(G.sp_off[gj[j].cloud] + k);
  }
}
static void gpu_place(void *ctx, int j) {                         /* (the order backwards, in shares) */
  int n = *(int *)ctx, share = 1 << 14;
  for (int i = j * share; i < n && i < (j + 1) * share; i++) G.ord[i] = (uint32_t)sk_a[n - 1 - i];
}
static int gpu_sort_splats(void) {
  size_t cap = 0;
  for (int d = 0; d < nsdraws; d++) { int id = sdraws[d]; if (id >= 0 && id < nclouds && clouds[id].s) cap += (size_t)clouds[id].n; }
  if (!cap) return 0;
  if (cap > csk) {
    uint64_t *a = realloc(sk_a, sizeof *a * cap), *b = realloc(sk_b, sizeof *b * cap);
    if (a) sk_a = a;
    if (b) sk_b = b;
    if (!a || !b) return 0;
    csk = cap;
  }
  if (cap > G.cord) { uint32_t *o = realloc(G.ord, sizeof *o * cap); if (!o) return 0; G.ord = o; G.cord = cap; }
  float tx_ = cam.cx / cam.focal, ty_ = cam.cy / cam.focal, kx = sqrtf(1 + tx_ * tx_), ky = sqrtf(1 + ty_ * ty_);
  ngj = 0; nsplat_culled = 0;
  for (int d = 0; d < nsdraws; d++) {
    int id = sdraws[d];
    if (id < 0 || id >= nclouds || !clouds[id].s || id >= G.nsp_off) continue;
    const Cloud *c = &clouds[id];
    int nj = (c->n + SCHUNK - 1) / SCHUNK;
    if (!grow((void **)&gj, &cgj, ngj + nj, sizeof *gj)) return 0;
    for (int j = 0; j < nj; j++) {
      if (c->jb) {                                      /* (a chunk wholly out of view: none of it) */
        const float *b = c->jb + j * 4; V3 q = vsub(v3(b[0], b[1], b[2]), cam.c); float r = b[3];
        float tz = vdot(q, cam.f), tx = vdot(q, cam.r), ty = vdot(q, cam.u);
        if (tz < 0.2f - r || fabsf(tx) - tz * tx_ > r * kx || fabsf(ty) - tz * ty_ > r * ky) { nsplat_culled++; continue; }
      }
      gj[ngj++] = (GJob){ id, j * SCHUNK, 0 };
    }
  }
  par_for(ngj, gpu_count, NULL);
  int n = 0;
  for (int j = 0; j < ngj; j++) { int m = gj[j].at; gj[j].at = n; n += m; }
  par_for(ngj, gpu_keys, NULL);
  uint64_t *order = sort_keys(sk_a, sk_b, n);
  if (!order) return 0;
  if (order != sk_a) { sk_b = sk_a; sk_a = order; }
  par_for((n + (1 << 14) - 1) >> 14, gpu_place, &n);
  nsplat_vis = n; nsplat_ent = 0;
  return n;
}

/* one render, on the GPU: 1 when it drew it (else the CPU draws it) */
static int gpu_render(uint32_t *fb, int W, int H, int x, int y, int w, int h) {
  gpu_drew = 0;
  if (gpu_state < 0) return 0;
  if (!gpu_state) {
    const char *e = getenv("LINDEN_GPU");
    if (!e || !e[0] || e[0] == '0') { gpu_state = -1; return 0; }
    if (!gpu_init()) return 0;
    gpu_state = 1;
  }
  if (w <= 0 || h <= 0) { x = 0; y = 0; w = W; h = H; }
  if (x < 0) { w += x; x = 0; }
  if (y < 0) { h += y; y = 0; }
  if (x + w > W) w = W - x;
  if (y + h > H) h = H - y;
  if (w <= 0 || h <= 0) return 1;
  if (w > G.maxtex || h > G.maxtex) return 0;
  double t0 = now_ms();
  /* the camera and the sun's box, as the CPU's render sets them */
  float cy_ = cosf(view.yaw), sy_ = sinf(view.yaw), cp = cosf(view.pitch), sp = sinf(view.pitch);
  cam.c = view.cam; cam.f = v3(sy_ * cp, sp, cy_ * cp); cam.r = v3(cy_, 0, -sy_); cam.u = vcross(cam.f, cam.r);
  cam.w = w; cam.h = h; cam.cx = (float)w * 0.5f; cam.cy = (float)h * 0.5f;
  cam.focal = (float)h * 0.5f / tanf(view.fov * (float)M_PI / 360.0f);
  {
    const char *e = getenv("LINDEN_SHADOW"); if (e && atoi(e) >= 256 && atoi(e) <= 8192) SM = atoi(e);
    if (SM > G.maxtex) SM = G.maxtex;
    sh.l = view.sun_dir;
    V3 up = fabsf(sh.l.y) > 0.99f ? v3(1, 0, 0) : v3(0, 1, 0);
    sh.r = vnorm(vcross(up, sh.l)); sh.u = vcross(sh.l, sh.r);
    sh.half = 28.0f; sh.texel = 2 * sh.half / (float)SM;
    V3 focus = vadd(cam.c, vmul(cam.f, sh.half * 0.6f));
    float step = sh.texel * (float)(SM / 16);
    float a = floorf(vdot(focus, sh.r) / step) * step, b = floorf(vdot(focus, sh.u) / step) * step, d = floorf(vdot(focus, sh.l) / step) * step;
    sh.c = vadd(vadd(vmul(sh.r, a), vmul(sh.u, b)), vmul(sh.l, d));
  }
  gpu_upload_meshes(); gpu_upload_textures(); gpu_upload_lf(); gpu_upload_splats();
  if (gpu_state < 0 || !gpu_targets(w, h)) return 0;
  /* the frame's lights */
  G.li_tw = G.maxtex; if (G.li_tw > nlights * 2) G.li_tw = nlights * 2 > 0 ? nlights * 2 : 1;
  if (nlights) {
    float *d = malloc(sizeof *d * 8 * (size_t)nlights); if (!d) return 0;
    for (int i = 0; i < nlights; i++) { const PLight *L = &lights[i]; float *o = d + i * 8; o[0] = L->p.x; o[1] = L->p.y; o[2] = L->p.z; o[3] = L->r; o[4] = L->c.x; o[5] = L->c.y; o[6] = L->c.z; o[7] = 0; }
    int ok = gl_float_rows(&G.li_tex, d, (size_t)nlights * 2, G.li_tw); free(d);
    if (!ok) return 0;
  }
  int nsp = G.sp_ok && nsdraws ? gpu_sort_splats() : 0;
  if (nsp) { gl.BindBuffer(GL_ARRAY_BUFFER, G.inst_vb); gl.BufferData(GL_ARRAY_BUFFER, (GLsizeiptr)(sizeof *G.ord * (size_t)nsp), G.ord, GL_STREAM_DRAW); }
  if (!nsp) { nsplat_vis = 0; nsplat_ent = 0; }
  double t1 = now_ms();

  /* 1. the sun's map: every mesh, both sides, the nearest the sun kept */
  gl.BindFramebuffer(GL_FRAMEBUFFER, G.sh_fb); gl.Viewport(0, 0, SM, SM);
  gl.Enable(GL_DEPTH_TEST); gl.DepthFunc(GL_LESS); gl.DepthMask(GL_TRUE); gl.Disable(GL_CULL_FACE); gl.Disable(GL_BLEND);
  gl.ClearDepthf(1.0f); gl.Clear(GL_DEPTH_BUFFER_BIT);
  gl.UseProgram(G.p_shadow);
  gl.Uniform3f(U(G.p_shadow, "u_shc"), sh.c.x, sh.c.y, sh.c.z); gl.Uniform3f(U(G.p_shadow, "u_shr"), sh.r.x, sh.r.y, sh.r.z);
  gl.Uniform3f(U(G.p_shadow, "u_shu"), sh.u.x, sh.u.y, sh.u.z); gl.Uniform3f(U(G.p_shadow, "u_shl"), sh.l.x, sh.l.y, sh.l.z);
  gl.Uniform1f(U(G.p_shadow, "u_half"), sh.half); gl.Uniform1f(U(G.p_shadow, "u_R"), GPU_SUN_R);
  int ntris = 0;
  for (int d = 0; d < ndraws; d++) {
    const Draw *dr = &draws[d]; float det;
    if (dr->mesh < 0 || dr->mesh >= G.nm || !G.m_vao[dr->mesh]) continue;
    if (!gl_draw_map(G.p_shadow, dr, &det)) continue;
    gl.BindVertexArray(G.m_vao[dr->mesh]); gl.DrawElements(GL_TRIANGLES, meshes[dr->mesh].ni, GL_UNSIGNED_INT, 0);
  }
  /* 2. the view: the sky, then every mesh seen */
  gl.BindFramebuffer(GL_FRAMEBUFFER, G.hdr_fb); gl.Viewport(0, 0, w, h);
  gl.Clear(GL_DEPTH_BUFFER_BIT);
  gl.Disable(GL_DEPTH_TEST);
  gl.UseProgram(G.p_sky); gl_common(G.p_sky); gl.BindVertexArray(G.vao_none); gl.DrawArrays(GL_TRIANGLES, 0, 3);
  gl.Enable(GL_DEPTH_TEST); gl.Enable(GL_CULL_FACE); gl.CullFace(GL_BACK);
  gl.UseProgram(G.p_mesh); gl_common(G.p_mesh);
  gl.ActiveTexture(GL_TEXTURE0 + 3); gl.BindTexture(GL_TEXTURE_2D, nlights ? G.li_tex : 0);
  gl.Uniform1i(U(G.p_mesh, "t_li"), 3); gl.Uniform1i(U(G.p_mesh, "u_nli"), nlights); gl.Uniform1i(U(G.p_mesh, "u_litw"), G.li_tw);
  gl.Uniform1i(U(G.p_mesh, "t_tex"), 0);
  for (int d = 0; d < ndraws; d++) {
    const Draw *dr = &draws[d]; float det;
    if (dr->mat == -2 || dr->mesh < 0 || dr->mesh >= G.nm || !G.m_vao[dr->mesh]) continue;
    if (!gl_draw_map(G.p_mesh, dr, &det)) continue;
    int mi = dr->mat >= 0 ? dr->mat : meshes[dr->mesh].mat;
    const Material *m = mi >= 0 && mi < nmats && mats[mi].set ? &mats[mi] : &default_mat;
    int tex = m->tex >= 0 && m->tex < G.nt && G.t_tex[m->tex];
    gl.Uniform3f(U(G.p_mesh, "u_alb"), m->albedo.x, m->albedo.y, m->albedo.z); gl.Uniform3f(U(G.p_mesh, "u_emit"), m->emit.x, m->emit.y, m->emit.z);
    gl.Uniform1f(U(G.p_mesh, "u_spec"), m->spec); gl.Uniform1f(U(G.p_mesh, "u_shin"), m->shin); gl.Uniform1f(U(G.p_mesh, "u_uvs"), m->uvs);
    gl.Uniform1i(U(G.p_mesh, "u_tex"), tex);
    gl.ActiveTexture(GL_TEXTURE0); gl.BindTexture(GL_TEXTURE_2D, tex ? G.t_tex[m->tex] : 0);
    gl.FrontFace(det < 0 ? GL_CW : GL_CCW);              /* (a mirroring map turns the winding over) */
    gl.BindVertexArray(G.m_vao[dr->mesh]); gl.DrawElements(GL_TRIANGLES, meshes[dr->mesh].ni, GL_UNSIGNED_INT, 0);
    ntris += meshes[dr->mesh].ni / 3;
  }
  gl.Disable(GL_CULL_FACE);
  /* 3. the splats, far to near, over what is there and behind nothing nearer */
  if (nsp) {
    gl.DepthMask(GL_FALSE); gl.Enable(GL_BLEND); gl.BlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    gl.UseProgram(G.p_splat); gl_common(G.p_splat);
    gl.Uniform1f(U(G.p_splat, "u_cx"), cam.cx); gl.Uniform1f(U(G.p_splat, "u_cy"), cam.cy); gl.Uniform1i(U(G.p_splat, "u_sprow"), G.sp_row);
    gl.ActiveTexture(GL_TEXTURE0 + 4); gl.BindTexture(GL_TEXTURE_2D, G.sp_tex); gl.Uniform1i(U(G.p_splat, "t_sp"), 4);
    gl.ActiveTexture(GL_TEXTURE0 + 5); gl.BindTexture(GL_TEXTURE_2D, G.untone_tex); gl.Uniform1i(U(G.p_splat, "t_un"), 5);
    gl.ActiveTexture(GL_TEXTURE0 + 3); gl.BindTexture(GL_TEXTURE_2D, nlights ? G.li_tex : 0);
    gl.Uniform1i(U(G.p_splat, "t_li"), 3); gl.Uniform1i(U(G.p_splat, "u_nli"), nlights); gl.Uniform1i(U(G.p_splat, "u_litw"), G.li_tw);
    gl.BindVertexArray(G.vao_quad); gl.DrawArraysInstanced(GL_TRIANGLE_STRIP, 0, 4, nsp);
    gl.Disable(GL_BLEND); gl.DepthMask(GL_TRUE);
  }
  gl.Disable(GL_DEPTH_TEST);
  /* 4. bloom */
  int bw = (w + 3) / 4, bh = (h + 3) / 4;
  gl.BindVertexArray(G.vao_none);
  if (view.bloom > 0) {
    gl.BindFramebuffer(GL_FRAMEBUFFER, G.bl_fb[0]); gl.Viewport(0, 0, bw, bh);
    gl.UseProgram(G.p_down); gl.ActiveTexture(GL_TEXTURE0); gl.BindTexture(GL_TEXTURE_2D, G.hdr_tex);
    gl.Uniform1i(U(G.p_down, "t_in"), 0); gl.Uniform1i(U(G.p_down, "u_iw"), w); gl.Uniform1i(U(G.p_down, "u_ih"), h);
    gl.DrawArrays(GL_TRIANGLES, 0, 3);
    gl.UseProgram(G.p_blur); gl.Uniform1i(U(G.p_blur, "t_in"), 0); gl.Uniform1i(U(G.p_blur, "u_iw"), bw); gl.Uniform1i(U(G.p_blur, "u_ih"), bh);
    for (int pass = 0; pass < 4; pass++) {
      gl.BindFramebuffer(GL_FRAMEBUFFER, G.bl_fb[(pass + 1) & 1]); gl.BindTexture(GL_TEXTURE_2D, G.bl_tex[pass & 1]);
      gl.Uniform3i(U(G.p_blur, "u_dir"), pass & 1 ? 0 : 1, pass & 1 ? 1 : 0, 0);
      gl.DrawArrays(GL_TRIANGLES, 0, 3);
    }
  }
  /* 5. the tone curve, into bytes */
  gl.BindFramebuffer(GL_FRAMEBUFFER, G.out_fb); gl.Viewport(0, 0, w, h);
  gl.UseProgram(G.p_tone);
  gl.ActiveTexture(GL_TEXTURE0); gl.BindTexture(GL_TEXTURE_2D, G.hdr_tex); gl.Uniform1i(U(G.p_tone, "t_in"), 0);
  gl.ActiveTexture(GL_TEXTURE0 + 1); gl.BindTexture(GL_TEXTURE_2D, G.bl_tex[0]); gl.Uniform1i(U(G.p_tone, "t_bl"), 1);
  gl.ActiveTexture(GL_TEXTURE0 + 2); gl.BindTexture(GL_TEXTURE_2D, G.tone_tex); gl.Uniform1i(U(G.p_tone, "t_tone"), 2);
  gl.Uniform1i(U(G.p_tone, "u_bw"), bw); gl.Uniform1i(U(G.p_tone, "u_bh"), bh);
  gl.Uniform1f(U(G.p_tone, "u_exp"), view.exposure); gl.Uniform1f(U(G.p_tone, "u_bloom"), view.bloom);
  gl.DrawArrays(GL_TRIANGLES, 0, 3);
  double t2 = now_ms();
  /* read back, into the frame */
  size_t need = (size_t)w * h * 4;
  if (need > G.cpx) { uint8_t *q = realloc(G.px, need); if (!q) return 0; G.px = q; G.cpx = need; }
  gl.ReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, G.px);
  for (int r = 0; r < h; r++) {
    const uint8_t *s = G.px + (size_t)r * w * 4; uint32_t *o = fb + (size_t)(y + r) * W + x;
    for (int c = 0; c < w; c++) o[c] = (uint32_t)s[c * 4] << 16 | (uint32_t)s[c * 4 + 1] << 8 | s[c * 4 + 2];
  }
  double t3 = now_ms();
  GLenum err = gl.GetError();
  if (err) { fprintf(stderr, "linden: LINDEN_GPU: GL error 0x%x\n", err); gpu_off("a frame failed"); return 0; }
  g_stage[0] = t1 - t0; g_stage[1] = t2 - t1; g_stage[2] = t3 - t2; t_stage[5] = ntris;
  gpu_drew = 1;
  return 1;
}
