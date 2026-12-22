/* linden3d.c -- Linden's 3D renderer: meshes, a sun with a shadow map, point lights, and a LIGHT FIELD.
 *
 * WHAT A GAME GIVES IT.  Once, when the game starts (linden3d.lin's setup calls):
 *
 *     linden_mesh       id nv ni mat  v[nv*8]  ix[ni]     a mesh: per vertex x y z  nx ny nz  u v; triangles by index
 *                                                          (ni 0: every three vertices are a triangle; nv -1 with
 *                                                          ni 0: as many vertices as follow)
 *     linden_material   id r g b tex er eg eb spec shin uvs   albedo, a texture (-1: none), emission, a highlight, uv scale
 *     linden_texture    id w h  px[w*h]                    0xRRGGBB texels, row by row (mipmapped here)
 *     linden_lightfield pv[24]  c[n*28]                    the light field: the bake's parameters (l3.params; the grid
 *                                                          is 0-6), then 28 floats a probe (below)
 *     linden_splats     id scale  s[n*14]                  a cloud of splats (THE SPLATS, below): x y z  sx sy sz
 *                                                          qw qx qy qz  r g b  opacity each (scale as the light field's)
 *
 * and every frame, as commands of the frame's list (floats as their IEEE-754 bits, the way Lin hands them over):
 *
 *    16 render x y w h                      draw the view described so far into that part of the frame (w 0: all of it)
 *    17 camera px py pz yaw pitch fov       yaw 0 looks along +z, turning right as it grows; fov vertical, in degrees
 *    18 sun dx dy dz r g b                  the direction TO the sun, and its light
 *    19 sky zr zg zb hr hg hb gr gg gb      the sky's colour overhead, at the horizon, and the ground's below it
 *    20 fog density r g b
 *    21 light px py pz r g b radius         a point light, reaching radius
 *    22 draw mesh mat px py pz yaw pitch roll s   a mesh (mat -1: its own material; -2: only the sun's map sees it),
 *                                           turned and scaled
 *    23 post exposure bloom
 *    24 drawm mesh mat r00 r01 r02 tx r10 r11 r12 ty r20 r21 r22 tz   a mesh under any affine map
 *    25 splats id                           the cloud of splats id, as it was given
 *
 * A view's description (camera, sun, sky, fog, post) persists from frame to frame until it is stated again; the
 * meshes drawn and the point lights are the frame's own and go with the render that shows them.
 *
 * THE PIPELINE, every render, at the frame's own size (there is no resolution but the window's):
 *   1. every mesh drawn is moved into the world, culled against the view, and clipped at the near plane;
 *   2. the SHADOW MAP: the sun's view of a box around the camera, depth only, rasterised in bands across threads;
 *   3. the G-BUFFER: per pixel the nearest surface's depth, normal, texture coordinate and material -- in bands too,
 *      so no two threads ever write the same pixel;
 *   3b. THE SPLATS, if the frame shows any: sorted, blended nearest first in tiles, each pixel's stopping at the
 *      surface the G-buffer holds -- which is shaded only where some of it still shows;
 *   4. SHADING, per pixel, in HDR: the sun (through the shadow map, filtered), the point lights, a highlight, and the
 *      LIGHT FIELD for everything the sun does not reach directly -- then fog toward the sun's colour, or the sky;
 *   5. BLOOM: what is brighter than white, blurred at a quarter size and laid back over;
 *   6. a filmic tone curve and gamma (a table), into the frame's pixels.
 *
 * THE LIGHT FIELD (after the Hedgehog Engine's): light that has bounced is not computed per frame.  It is baked, when
 * the game starts, into a grid of probes over the level, each holding the light arriving at that point from every
 * direction as second-order spherical harmonics (9 coefficients a colour channel).  The bake is a Lin program
 * (examples/linden/lightfield.lin) -- a ray tracer whose every probe-and-ray is independent, so it runs as one GPU
 * kernel, or across the CPU's threads.  Here, a surface's indirect light is the irradiance of the eight probes around
 * it, weighted by distance and by whether they are in front of it, evaluated for its normal.  A probe the bake found
 * inside a wall (mostly backfaces around it) carries no weight.  Static and moving things are lit by the same field,
 * so a moving mesh picks up the colour of the walls it passes as the level does.
 *
 * Coordinates: y is up.  A triangle's front is the side cross(b - a, c - a) points to; backs are not drawn.
 */
#include "linden3d.h"
#include "collide.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <time.h>
#if !defined(__EMSCRIPTEN__) || defined(__EMSCRIPTEN_PTHREADS__)
#define R3D_THREADS 1
#include <pthread.h>
#include <unistd.h>
#endif

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

/* ---------------- small things ---------------- */
typedef struct { float x, y, z; } V3;
static inline V3 v3(float x, float y, float z) { V3 r = { x, y, z }; return r; }
static inline V3 vadd(V3 a, V3 b) { return v3(a.x + b.x, a.y + b.y, a.z + b.z); }
static inline V3 vsub(V3 a, V3 b) { return v3(a.x - b.x, a.y - b.y, a.z - b.z); }
static inline V3 vmul(V3 a, float s) { return v3(a.x * s, a.y * s, a.z * s); }
static inline V3 vmulv(V3 a, V3 b) { return v3(a.x * b.x, a.y * b.y, a.z * b.z); }
static inline float vdot(V3 a, V3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
static inline V3 vcross(V3 a, V3 b) { return v3(a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x); }
static inline V3 vnorm(V3 a) { float l = sqrtf(vdot(a, a)); return l > 1e-20f ? vmul(a, 1.0f / l) : v3(0, 1, 0); }
static inline float fsat(float x) { return x < 0 ? 0 : x > 1 ? 1 : x; }
static inline float fmaxf_(float a, float b) { return a > b ? a : b; }
static inline float fminf_(float a, float b) { return a < b ? a : b; }
static inline float fbits(int64_t w) { double d; memcpy(&d, &w, 8); return (float)d; }   /* a Lin float, from its bits */
static double now_ms(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6; }

/* ---------------- threads: a loop over n items, shared out as they are taken ---------------- */
typedef void (*ParFn)(void *ctx, int i);
static int nthreads_;
static int nthreads(void) {
  if (nthreads_) return nthreads_;
  const char *e = getenv("LINDEN_THREADS");
  int n = e ? atoi(e) : 0;
#ifdef R3D_THREADS
  if (n < 1) n = (int)sysconf(_SC_NPROCESSORS_ONLN);
#endif
  if (n < 1) n = 1;
  if (n > 64) n = 64;
  return nthreads_ = n;
}
#ifdef R3D_THREADS
typedef struct { ParFn fn; void *ctx; int n; int next; } ParJob;
static void par_run(ParJob *j) { for (int i; (i = __sync_fetch_and_add(&j->next, 1)) < j->n; ) j->fn(j->ctx, i); }
#ifdef __EMSCRIPTEN__
/* (in a page the threads are workers of one pool, which the compiled units' tasks take from too: a thread kept here
   would be one they never get, so each loop's threads are made and joined, as they are given back) */
static void *par_worker(void *v) { par_run(v); return NULL; }
static void par_for(int n, ParFn fn, void *ctx) {
  int t = nthreads(); if (t > n) t = n;
  ParJob j = { fn, ctx, n, 0 };
  if (t <= 1) { par_run(&j); return; }
  pthread_t th[64]; int made = 0;
  for (int k = 1; k < t; k++) if (pthread_create(&th[made], NULL, par_worker, &j) == 0) made++;
  par_run(&j);
  for (int k = 0; k < made; k++) pthread_join(th[k], NULL);
}
#else
/* THE THREADS ARE KEPT.  A frame shares out ten loops or so, and making and joining the threads for each cost 75 us
   a loop (measured, 3 threads) -- most of a millisecond a frame.  So they are made once and wait for the next loop. */
static pthread_mutex_t par_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t par_go = PTHREAD_COND_INITIALIZER, par_done = PTHREAD_COND_INITIALIZER;
static ParJob *par_job; static unsigned par_gen; static int par_busy, par_made;
static void *par_worker(void *v) {
  (void)v; unsigned seen = 0;
  pthread_mutex_lock(&par_mu);
  for (;;) {
    while (par_gen == seen) pthread_cond_wait(&par_go, &par_mu);
    seen = par_gen; ParJob *j = par_job;
    pthread_mutex_unlock(&par_mu);
    par_run(j);
    pthread_mutex_lock(&par_mu);
    if (--par_busy == 0) pthread_cond_signal(&par_done);
  }
  return NULL;
}
static void par_for(int n, ParFn fn, void *ctx) {
  ParJob j = { fn, ctx, n, 0 };
  int t = nthreads();
  if (t > 1 && !par_made) {                       /* (the pool, the first time: as many as can be made) */
    par_made = -1;
    for (int k = 1; k < t; k++) { pthread_t th; if (pthread_create(&th, NULL, par_worker, NULL) == 0) { pthread_detach(th); par_made = par_made < 0 ? 1 : par_made + 1; } }
  }
  if (t <= 1 || n <= 1 || par_made <= 0) { par_run(&j); return; }
  pthread_mutex_lock(&par_mu);
  par_job = &j; par_busy = par_made; par_gen++;
  pthread_cond_broadcast(&par_go);
  pthread_mutex_unlock(&par_mu);
  par_run(&j);
  pthread_mutex_lock(&par_mu);
  while (par_busy > 0) pthread_cond_wait(&par_done, &par_mu);
  pthread_mutex_unlock(&par_mu);
}
#endif
#else
static void par_for(int n, ParFn fn, void *ctx) { for (int i = 0; i < n; i++) fn(ctx, i); }
#endif

/* ---------------- what the game gave once ---------------- */
typedef struct { int nv, ni, mat; float *v; int *ix; V3 c; float r; } Mesh;            /* (c, r: a bounding sphere) */
typedef struct { V3 albedo, emit; int tex; float spec, shin, uvs; int set; } Material;
typedef struct { int w, h, nlev; float *lev[16]; } Texture;                               /* (linear RGB, 3 floats a texel) */
static Mesh *meshes; static int nmeshes;
static Material *mats; static int nmats;
static Texture *texs; static int ntexs;

static int grow(void **p, int *n, int want, size_t sz) {
  if (want <= *n) return 1;
  int c = *n ? *n : 8; while (c < want) c *= 2;
  void *q = realloc(*p, sz * (size_t)c); if (!q) return 0;
  memset((char *)q + sz * (size_t)*n, 0, sz * (size_t)(c - *n));
  *p = q; *n = c; return 1;
}
static float srgb_lin(int c) { float x = (float)c / 255.0f; return x <= 0.04045f ? x / 12.92f : powf((x + 0.055f) / 1.055f, 2.4f); }

/* THE LIGHT FIELD: nx*ny*nz probes from (ox, oy, oz), sp apart; each 27 coefficients (9 a channel, as the bake gives
   them: radiance projected on the real SH basis) and its validity.  Kept as irradiance -- each band already convolved
   with the cosine lobe and divided by pi, its basis constants folded in -- so a lookup is one dot product a channel. */
static struct { int on, nx, ny, nz; V3 o; float sp; float *c; float *valid; } lf;
static unsigned lf_gen = 1;                                        /* (which bake: a cloud lit by another is lit again) */
static const float SH_A[9] = { 3.14159265f, 2.09439510f, 2.09439510f, 2.09439510f, 0.78539816f, 0.78539816f, 0.78539816f, 0.78539816f, 0.78539816f };
static const float SH_Y[9] = { 0.282095f, 0.488603f, 0.488603f, 0.488603f, 1.092548f, 1.092548f, 0.315392f, 1.092548f, 0.546274f };
static inline void sh_basis(V3 n, float b[9]) {                  /* the polynomials, without their constants */
  b[0] = 1; b[1] = n.y; b[2] = n.z; b[3] = n.x; b[4] = n.x * n.y; b[5] = n.y * n.z; b[6] = 3 * n.z * n.z - 1; b[7] = n.x * n.z; b[8] = n.x * n.x - n.y * n.y;
}

static unsigned mesh_gen;
static unsigned tex_gen, cloud_gen;                                 /* (for the GPU: what it holds of them is stale) */
static int call_mesh(int argc, const int64_t *a) {
  if (argc < 4) return 0;
  int id = (int)a[0], nv = (int)a[1], ni = (int)a[2];
  if (nv == -1 && ni == 0) nv = (argc - 4) / 8;              /* (-1: as many as were given) */
  if (id < 0 || id > 65535 || nv < 0 || ni < 0 || ni % 3 || 4 + (int64_t)nv * 8 + ni > argc) return 0;
  int seq = ni == 0;                                         /* (no indices: the vertices are the triangles, in order) */
  if (seq) ni = nv - nv % 3;
  if (!grow((void **)&meshes, &nmeshes, id + 1, sizeof *meshes)) return 0;
  Mesh *m = &meshes[id];
  free(m->v); free(m->ix);
  mesh_gen++;                                                /* (what the sun's cached map shows may have changed) */
  m->nv = nv; m->ni = ni; m->mat = (int)a[3];
  m->v = malloc(sizeof *m->v * (size_t)(nv * 8 + 1)); m->ix = malloc(sizeof *m->ix * (size_t)(ni + 1));
  if (!m->v || !m->ix) { m->nv = m->ni = 0; return 0; }
  const int64_t *p = a + 4;
  for (int i = 0; i < nv * 8; i++) m->v[i] = fbits(p[i]);
  for (int i = 0; i < ni; i++) { int64_t k = seq ? i : p[nv * 8 + i]; m->ix[i] = k >= 0 && k < nv ? (int)k : 0; }
  V3 lo = v3(1e30f, 1e30f, 1e30f), hi = v3(-1e30f, -1e30f, -1e30f);
  for (int i = 0; i < nv; i++) { float *v = m->v + i * 8;
    lo = v3(fminf_(lo.x, v[0]), fminf_(lo.y, v[1]), fminf_(lo.z, v[2])); hi = v3(fmaxf_(hi.x, v[0]), fmaxf_(hi.y, v[1]), fmaxf_(hi.z, v[2])); }
  m->c = nv ? vmul(vadd(lo, hi), 0.5f) : v3(0, 0, 0); m->r = 0;
  for (int i = 0; i < nv; i++) { V3 d = vsub(v3(m->v[i * 8], m->v[i * 8 + 1], m->v[i * 8 + 2]), m->c); float r = sqrtf(vdot(d, d)); if (r > m->r) m->r = r; }
  return 1;
}
static int call_material(int argc, const int64_t *a) {
  if (argc < 11) return 0;
  int id = (int)a[0];
  if (id < 0 || id > 65535 || !grow((void **)&mats, &nmats, id + 1, sizeof *mats)) return 0;
  Material *m = &mats[id];
  m->albedo = v3(fbits(a[1]), fbits(a[2]), fbits(a[3])); m->tex = (int)a[4];
  m->emit = v3(fbits(a[5]), fbits(a[6]), fbits(a[7])); m->spec = fbits(a[8]); m->shin = fbits(a[9]); m->uvs = fbits(a[10]);
  if (m->shin < 1) m->shin = 1;
  if (m->uvs == 0) m->uvs = 1;
  m->set = 1;
  return 1;
}
static int call_texture(int argc, const int64_t *a) {
  if (argc < 3) return 0;
  int id = (int)a[0], w = (int)a[1], h = (int)a[2];
  if (id < 0 || id > 65535 || w < 1 || h < 1 || w > 8192 || h > 8192 || 3 + (int64_t)w * h > argc) return 0;
  if (!grow((void **)&texs, &ntexs, id + 1, sizeof *texs)) return 0;
  Texture *t = &texs[id];
  for (int l = 0; l < t->nlev; l++) free(t->lev[l]);
  t->w = w; t->h = h; t->nlev = 0;
  float *l0 = malloc(sizeof *l0 * 3 * (size_t)w * h); if (!l0) return 0;
  for (int i = 0; i < w * h; i++) { int64_t c = a[3 + i]; l0[i * 3] = srgb_lin((int)(c >> 16 & 255)); l0[i * 3 + 1] = srgb_lin((int)(c >> 8 & 255)); l0[i * 3 + 2] = srgb_lin((int)(c & 255)); }
  t->lev[t->nlev++] = l0;
  int lw = w, lh = h;                                        /* mipmaps: each level the 2x2 average of the last */
  while ((lw > 1 || lh > 1) && t->nlev < 16) {
    int nw = lw > 1 ? lw / 2 : 1, nh = lh > 1 ? lh / 2 : 1; float *s = t->lev[t->nlev - 1], *d = malloc(sizeof *d * 3 * (size_t)nw * nh);
    if (!d) break;
    for (int y = 0; y < nh; y++) for (int x = 0; x < nw; x++) for (int c = 0; c < 3; c++) {
      int x0 = x * 2 < lw ? x * 2 : lw - 1, x1 = x * 2 + 1 < lw ? x * 2 + 1 : lw - 1, y0 = y * 2 < lh ? y * 2 : lh - 1, y1 = y * 2 + 1 < lh ? y * 2 + 1 : lh - 1;
      d[(y * nw + x) * 3 + c] = 0.25f * (s[(y0 * lw + x0) * 3 + c] + s[(y0 * lw + x1) * 3 + c] + s[(y1 * lw + x0) * 3 + c] + s[(y1 * lw + x1) * 3 + c]);
    }
    t->lev[t->nlev++] = d; lw = nw; lh = nh;
  }
  tex_gen++;
  return 1;
}
/* (a light field's number: its float's bits, or a fixed-point integer, the value times the scale) */
static float lf_num(int64_t x, int64_t scale) { return scale ? (float)((double)x / (double)scale) : fbits(x); }
static int call_lightfield(int argc, const int64_t *a) {
  /* the scale (0: each number is a float's bits; else a fixed-point integer, the value times the scale -- l3.bake's
     are, times 1024), the bake's parameters (24 numbers: l3.params), then 28 numbers a probe.  (The leading word
     also makes the numbers the list's rest, which Lin hands over flat.) */
  if (argc < 25 || a[0] < 0) return 0;
  int64_t sc = a[0];
  a++; argc--;
  float nxf = lf_num(a[4], sc), nyf = lf_num(a[5], sc), nzf = lf_num(a[6], sc);
  if (!(nxf >= 1 && nyf >= 1 && nzf >= 1 && nxf * nyf * nzf <= 4000000)) return 0;
  int nx = (int)(nxf + 0.5f), ny = (int)(nyf + 0.5f), nz = (int)(nzf + 0.5f);
  if (24 + (int64_t)nx * ny * nz * 28 > argc) return 0;
  int n = nx * ny * nz;
  float *c = malloc(sizeof *c * 27 * (size_t)n), *v = malloc(sizeof *v * (size_t)n);
  if (!c || !v) { free(c); free(v); return 0; }
  for (int i = 0; i < n; i++) {
    const int64_t *p = a + 24 + (int64_t)i * 28;
    for (int ch = 0; ch < 3; ch++) for (int k = 0; k < 9; k++) c[i * 27 + ch * 9 + k] = lf_num(p[ch * 9 + k], sc) * SH_A[k] * SH_Y[k] * SH_Y[k] / (float)M_PI;
    v[i] = lf_num(p[27], sc);
  }
  free(lf.c); free(lf.valid);
  lf.c = c; lf.valid = v; lf.nx = nx; lf.ny = ny; lf.nz = nz;
  lf.o = v3(lf_num(a[0], sc), lf_num(a[1], sc), lf_num(a[2], sc)); lf.sp = lf_num(a[3], sc); if (lf.sp <= 0) lf.sp = 1;
  lf.on = 1; lf_gen++;
  return 1;
}

/* THE SPLATS: the world that stands still, as a cloud of 3D Gaussians (after Kerbl et al., "3D Gaussian Splatting").
   Each is a centre, three scales along the axes of a rotation, a colour and an opacity; its normal is the axis it is
   thinnest along.  They are not shaded per pixel: each is lit once (the light field, kept until it is baked again)
   and per frame (the sun, through the shadow map -- so what moves shadows them), and then blended, nearest first,
   over what the meshes drew in front of nothing nearer.  A splat's own light is a colour, not a surface's. */
typedef struct { V3 p; float cov[6]; V3 n; V3 alb; float op; V3 irr; } Splat;   /* cov: xx xy xz yy yz zz */
/* baked: a cloud loaded from a splat pack (linden_splatpack) -- its colours are the light the camera saw, not a
   surface's: alb holds that light (made radiance: the tone curve undone) and w how it changes with the view (a
   vector a channel, dotted with the direction it is seen from), and it is not lit again.  jb: each job's bounds (a
   sphere: centre, radius), so a job wholly out of view is skipped. */
typedef struct { int n; Splat *s; unsigned lit; int baked; float *w; float *jb; } Cloud;
static Cloud *clouds; static int nclouds;
#define SCHUNK 2048
static void cloud_bounds(Cloud *c) {
  int nj = (c->n + SCHUNK - 1) / SCHUNK;
  free(c->jb); c->jb = malloc(sizeof *c->jb * 4 * (size_t)(nj ? nj : 1));
  if (!c->jb) return;
  for (int j = 0; j < nj; j++) {
    int k0 = j * SCHUNK, k1 = k0 + SCHUNK < c->n ? k0 + SCHUNK : c->n;
    V3 lo = v3(1e30f, 1e30f, 1e30f), hi = v3(-1e30f, -1e30f, -1e30f); float reach = 0;
    for (int k = k0; k < k1; k++) {
      const Splat *t = &c->s[k];
      lo = v3(fminf_(lo.x, t->p.x), fminf_(lo.y, t->p.y), fminf_(lo.z, t->p.z));
      hi = v3(fmaxf_(hi.x, t->p.x), fmaxf_(hi.y, t->p.y), fmaxf_(hi.z, t->p.z));
      float r = 3.0f * sqrtf(fmaxf_(t->cov[0], fmaxf_(t->cov[3], t->cov[5]))); if (r > reach) reach = r;
    }
    V3 m = vmul(vadd(lo, hi), 0.5f), e = vsub(hi, m);
    c->jb[j * 4] = m.x; c->jb[j * 4 + 1] = m.y; c->jb[j * 4 + 2] = m.z; c->jb[j * 4 + 3] = sqrtf(vdot(e, e)) + reach;
  }
}
static void splat_cov(Splat *t, float sx, float sy, float sz, float qw, float qx, float qy, float qz) {
  float ql = sqrtf(qw * qw + qx * qx + qy * qy + qz * qz);
  if (ql < 1e-12f) { qw = 1; qx = qy = qz = 0; } else { qw /= ql; qx /= ql; qy /= ql; qz /= ql; }
  float R[3][3] = {
    { 1 - 2 * (qy * qy + qz * qz), 2 * (qx * qy - qw * qz), 2 * (qx * qz + qw * qy) },
    { 2 * (qx * qy + qw * qz), 1 - 2 * (qx * qx + qz * qz), 2 * (qy * qz - qw * qx) },
    { 2 * (qx * qz - qw * qy), 2 * (qy * qz + qw * qx), 1 - 2 * (qx * qx + qy * qy) } };
  float s2[3] = { sx * sx, sy * sy, sz * sz };
  float C[3][3];
  for (int r = 0; r < 3; r++) for (int k = 0; k < 3; k++) C[r][k] = R[r][0] * s2[0] * R[k][0] + R[r][1] * s2[1] * R[k][1] + R[r][2] * s2[2] * R[k][2];
  t->cov[0] = C[0][0]; t->cov[1] = C[0][1]; t->cov[2] = C[0][2]; t->cov[3] = C[1][1]; t->cov[4] = C[1][2]; t->cov[5] = C[2][2];
  int ax = sz <= sx && sz <= sy ? 2 : sy <= sx ? 1 : 0;             /* (the thinnest axis: its normal) */
  t->n = vnorm(v3(R[0][ax], R[1][ax], R[2][ax]));
}
static int call_splats(int argc, const int64_t *a) {
  /* id, the scale (as linden_lightfield's: 0 floats' bits, else fixed point), then 14 numbers a splat:
     x y z  sx sy sz  qw qx qy qz  r g b  opacity */
  if (argc < 2) return 0;
  int id = (int)a[0]; int64_t sc = a[1];
  if (id < 0 || id > 65535 || sc < 0) return 0;
  int n = (argc - 2) / 14;
  if (!grow((void **)&clouds, &nclouds, id + 1, sizeof *clouds)) return 0;
  Cloud *c = &clouds[id];
  Splat *s = malloc(sizeof *s * (size_t)(n + 1)); if (!s) return 0;
  for (int i = 0; i < n; i++) {
    const int64_t *q = a + 2 + (int64_t)i * 14;
    float v[14]; for (int k = 0; k < 14; k++) v[k] = lf_num(q[k], sc);
    Splat *t = &s[i];
    t->p = v3(v[0], v[1], v[2]);
    splat_cov(t, fmaxf_(fabsf(v[3]), 1e-4f), fmaxf_(fabsf(v[4]), 1e-4f), fmaxf_(fabsf(v[5]), 1e-4f), v[6], v[7], v[8], v[9]);
    t->alb = v3(fsat(v[10]), fsat(v[11]), fsat(v[12])); t->op = fsat(v[13]);
    t->irr = v3(0, 0, 0);
  }
  free(c->s); free(c->w); c->s = s; c->w = NULL; c->n = n; c->lit = 0; c->baked = 0;
  cloud_bounds(c); cloud_gen++;
  return 1;
}
#include "splatpack_load.h"

int r3d_call(const char *fn, int argc, const int64_t *args, int64_t *out) {
  int r;
  if (!strcmp(fn, "mesh")) r = call_mesh(argc, args);
  else if (!strcmp(fn, "material")) r = call_material(argc, args);
  else if (!strcmp(fn, "texture")) r = call_texture(argc, args);
  else if (!strcmp(fn, "lightfield")) r = call_lightfield(argc, args);
  else if (!strcmp(fn, "splats")) r = call_splats(argc, args);
  else if (!strcmp(fn, "splatpack")) r = call_splatpack(argc, args);
  else return 0;
  *out = r;
  return 1;
}

/* ---------------- the view: what the frame says ---------------- */
typedef struct { int mesh, mat; float m[12]; } Draw;                  /* m: rows of a 3x4 affine map */
typedef struct { V3 p, c; float r; } PLight;
static struct {
  V3 cam; float yaw, pitch, fov;
  V3 sun_dir, sun_col; V3 zenith, horizon, ground; float fog; V3 fog_col; float exposure, bloom;
  int inited;
} view;
static Draw *draws; static int ndraws, cdraws;
static int *sdraws; static int nsdraws, csdraws;                     /* (the clouds of splats the frame shows) */
static PLight *lights; static int nlights, clights;   /* (the frame's point lights: as many as it has) */
static void view_init(void) {
  if (view.inited) return;
  view.inited = 1;
  view.cam = v3(0, 2, -6); view.fov = 60;
  view.sun_dir = vnorm(v3(0.4f, 0.8f, 0.3f)); view.sun_col = v3(3, 2.8f, 2.5f);
  view.zenith = v3(0.25f, 0.45f, 0.85f); view.horizon = v3(0.75f, 0.85f, 0.95f); view.ground = v3(0.3f, 0.28f, 0.25f);
  view.fog = 0.004f; view.fog_col = v3(0.7f, 0.8f, 0.9f); view.exposure = 0.6f; view.bloom = 0.6f;
}
static void rot_ypr(float yaw, float pitch, float roll, float s, float m[12], V3 t) {
  float cy = cosf(yaw), sy = sinf(yaw), cp = cosf(pitch), sp = sinf(pitch), cr = cosf(roll), sr = sinf(roll);
  /* R = Ry(yaw) * Rx(pitch) * Rz(roll) */
  float r[3][3] = {
    { cy * cr + sy * sp * sr, -cy * sr + sy * sp * cr, sy * cp },
    { cp * sr, cp * cr, -sp },
    { -sy * cr + cy * sp * sr, sy * sr + cy * sp * cr, cy * cp } };
  for (int i = 0; i < 3; i++) { for (int j = 0; j < 3; j++) m[i * 4 + j] = r[i][j] * s; }
  m[3] = t.x; m[7] = t.y; m[11] = t.z;
}
static void add_draw(int mesh, int mat, const float m[12]) {
  if (ndraws == cdraws) { int c = cdraws ? cdraws * 2 : 64; Draw *d = realloc(draws, sizeof *d * (size_t)c); if (!d) return; draws = d; cdraws = c; }
  Draw *d = &draws[ndraws++]; d->mesh = mesh; d->mat = mat; memcpy(d->m, m, sizeof d->m);
}

int r3d_len(int64_t op) {
  static const int len[] = { 4, 6, 6, 9, 4, 7, 9, 2, 14, 1 };
  return op >= 16 && op < 16 + (int64_t)(sizeof len / sizeof *len) ? len[op - 16] : -1;
}

/* ---------------- one render ---------------- */
/* a triangle on the screen: positions, 1/z, and what is interpolated (over z: the world normal and uv) */
typedef struct { float x[3], y[3], iz[3]; float n[3][3], uv[3][2]; int mat; int x0, y0, x1, y1; } STri;
typedef struct { float z, nx, ny, nz, u, v; int mat; float pad; } GPix;   /* mat < 0: nothing here (the sky) */
static STri *stris; static int nstris, cstris;
static STri *htris; static int nhtris, chtris;                      /* (the shadow map's: x, y in its texels, iz = depth) */
/* THE SUN'S MAP, KEPT.  Most of what the sun sees stands still -- the ground, the walls -- and drawing it into the map
   was a fifth of a frame (the ground alone covers every texel).  So the map of the draws that did not move since the
   last frame is kept (smap_st), and a frame copies back only what last frame's moving draws covered and draws the
   moving ones on top.  It is drawn again when what it shows changes: the sun's box moves (it is snapped to a coarse
   grid, so that is seldom), a mesh is uploaded, or the draws that stand still are not the ones it holds. */
static STri *ctris; static int nctris, cctris;                      /* (the kept map's triangles, when it is drawn again) */
static float *smap_st; static int st_ok, st_sm; static unsigned st_gen; static V3 st_c, st_l;
static Draw *st_draws; static int nst_draws, cst_draws;             /* the draws smap_st holds */
static Draw *prev_draws; static int nprev_draws, cprev_draws;       /* last frame's */
static unsigned char *dstat; static int cdstat;                     /* this frame's: 1 = drawn into smap_st (not each frame) */
static int dirty_x0, dirty_y0, dirty_x1 = -1, dirty_y1 = -1;        /* what last frame's moving draws covered in smap */
static GPix *gbuf; static float *hdr; static size_t gcap;
/* what the splats left of each pixel: how much of the surface behind them shows (T), and their own light -- 4 floats
   a pixel, when the frame draws splats (sp_on); a pixel they cover is not shaded at all */
static float *sp_tc; static size_t sp_cap; static int sp_on;
static float *smap; static int SM = 2048;                           /* the shadow map: depth toward the sun, the nearest kept */
static struct { V3 c, r, u, f; float focal, cx, cy; int w, h; } cam;   /* the camera of this render */
static struct { V3 c, r, u, l; float half, texel; } sh;              /* the sun's view */
static double t_stage[8];

static int push_tri(STri **a, int *n, int *c) {
  if (*n == *c) { int k = *c ? *c * 2 : 1024; STri *t = realloc(*a, sizeof *t * (size_t)k); if (!t) return 0; *a = t; *c = k; }
  (*n)++; return 1;
}

/* the camera's view of one triangle, clipped at the near plane: 0, 1 or 2 screen triangles */
#define NEAR 0.05f
typedef struct { V3 p; V3 n; float u, v; } CV;                       /* a vertex in view space, with its attributes */
static void emit_screen(const CV *a, const CV *b, const CV *c, int mat) {
  const CV *v[3] = { a, b, c };
  float xs[3], ys[3];
  for (int i = 0; i < 3; i++) { float iz = 1.0f / v[i]->p.z; xs[i] = cam.cx + v[i]->p.x * cam.focal * iz; ys[i] = cam.cy - v[i]->p.y * cam.focal * iz; }
  float minx = fminf_(xs[0], fminf_(xs[1], xs[2])), maxx = fmaxf_(xs[0], fmaxf_(xs[1], xs[2]));
  float miny = fminf_(ys[0], fminf_(ys[1], ys[2])), maxy = fmaxf_(ys[0], fmaxf_(ys[1], ys[2]));
  if (maxx < 0 || maxy < 0 || minx >= cam.w || miny >= cam.h) return;
  float area = (xs[1] - xs[0]) * (ys[2] - ys[0]) - (ys[1] - ys[0]) * (xs[2] - xs[0]);
  if (fabsf(area) < 1e-12f) return;
  if (!push_tri(&stris, &nstris, &cstris)) return;
  STri *t = &stris[nstris - 1];
  for (int i = 0; i < 3; i++) {
    float iz = 1.0f / v[i]->p.z;
    t->x[i] = xs[i]; t->y[i] = ys[i]; t->iz[i] = iz;
    t->n[i][0] = v[i]->n.x * iz; t->n[i][1] = v[i]->n.y * iz; t->n[i][2] = v[i]->n.z * iz;
    t->uv[i][0] = v[i]->u * iz; t->uv[i][1] = v[i]->v * iz;
  }
  t->mat = mat;
  t->x0 = minx < 0 ? 0 : (int)minx; t->y0 = miny < 0 ? 0 : (int)miny;
  t->x1 = maxx >= cam.w ? cam.w - 1 : (int)maxx; t->y1 = maxy >= cam.h ? cam.h - 1 : (int)maxy;
}
static CV cv_lerp(const CV *a, const CV *b, float t) {
  CV r; r.p = vadd(a->p, vmul(vsub(b->p, a->p), t)); r.n = vadd(a->n, vmul(vsub(b->n, a->n), t));
  r.u = a->u + (b->u - a->u) * t; r.v = a->v + (b->v - a->v) * t; return r;
}
static void clip_near(CV v[3], int mat) {
  int in[3], k = 0; for (int i = 0; i < 3; i++) { in[i] = v[i].p.z >= NEAR; k += in[i]; }
  if (k == 3) { emit_screen(&v[0], &v[1], &v[2], mat); return; }
  if (k == 0) return;
  CV out[4]; int n = 0;
  for (int i = 0; i < 3; i++) {
    const CV *a = &v[i], *b = &v[(i + 1) % 3];
    if (in[i]) out[n++] = *a;
    if (in[i] != in[(i + 1) % 3]) out[n++] = cv_lerp(a, b, (NEAR - a->p.z) / (b->p.z - a->p.z));
  }
  emit_screen(&out[0], &out[1], &out[2], mat);
  if (n == 4) emit_screen(&out[0], &out[2], &out[3], mat);
}

/* every mesh drawn, into the world and onto the screen (and the sun's map) */
static void setup_tris(int rebuild) {
  nstris = 0; nhtris = 0; nctris = 0;
  float tf = tanf(view.fov * (float)M_PI / 360.0f);
  float half_w = tf * (float)cam.w / (float)cam.h;
  for (int d = 0; d < ndraws; d++) {
    Draw *dr = &draws[d];
    if (dr->mesh < 0 || dr->mesh >= nmeshes || !meshes[dr->mesh].v) continue;
    Mesh *m = &meshes[dr->mesh];
    int mat = dr->mat >= 0 ? dr->mat : m->mat;
    int shadow_only = dr->mat == -2;                     /* (a splat world's stand-in: it casts, it is not seen) */
    const float *M = dr->m;
    /* the normal's map: the inverse transpose of the linear part, so a squashed mesh keeps its normals */
    float a = M[0], b = M[1], c = M[2], e = M[4], f = M[5], g = M[6], h = M[8], i = M[9], j = M[10];
    float det = a * (f * j - g * i) - b * (e * j - g * h) + c * (e * i - f * h);
    if (fabsf(det) < 1e-20f) continue;
    float N[9] = { (f * j - g * i), -(e * j - g * h), (e * i - f * h),
                   -(b * j - c * i), (a * j - c * h), -(a * i - b * h),
                   (b * g - c * f), -(a * g - c * e), (a * f - b * e) };
    /* the bounding sphere, against the view and the sun's box */
    V3 wc = v3(M[0] * m->c.x + M[1] * m->c.y + M[2] * m->c.z + M[3], M[4] * m->c.x + M[5] * m->c.y + M[6] * m->c.z + M[7], M[8] * m->c.x + M[9] * m->c.y + M[10] * m->c.z + M[11]);
    float sc = sqrtf(fmaxf_(M[0] * M[0] + M[4] * M[4] + M[8] * M[8], fmaxf_(M[1] * M[1] + M[5] * M[5] + M[9] * M[9], M[2] * M[2] + M[6] * M[6] + M[10] * M[10])));
    float wr = m->r * sc;
    V3 rel = vsub(wc, cam.c);
    float vz = vdot(rel, cam.f), vx = vdot(rel, cam.r), vy = vdot(rel, cam.u);
    float sx = vdot(vsub(wc, sh.c), sh.r), sy = vdot(vsub(wc, sh.c), sh.u);
    int in_view = !shadow_only && vz + wr >= NEAR && fabsf(vx) - wr <= vz * half_w * 1.05f + wr && fabsf(vy) - wr <= vz * tf * 1.05f + wr;
    int in_sun = fabsf(sx) - wr <= sh.half && fabsf(sy) - wr <= sh.half;
    int kept = dstat[d];                                 /* (its shadow is in the kept map: drawn only when that is) */
    if (kept && !rebuild) in_sun = 0;
    STri **ha = kept ? &ctris : &htris; int *hn = kept ? &nctris : &nhtris, *hc = kept ? &cctris : &chtris;
    if (!in_view && !in_sun) continue;
    for (int t = 0; t + 2 < m->ni; t += 3) {
      V3 wp[3], wn[3]; float uv[3][2];
      for (int k = 0; k < 3; k++) {
        const float *v = m->v + m->ix[t + k] * 8;
        wp[k] = v3(M[0] * v[0] + M[1] * v[1] + M[2] * v[2] + M[3], M[4] * v[0] + M[5] * v[1] + M[6] * v[2] + M[7], M[8] * v[0] + M[9] * v[1] + M[10] * v[2] + M[11]);
        wn[k] = vnorm(v3(N[0] * v[3] + N[3] * v[4] + N[6] * v[5], N[1] * v[3] + N[4] * v[4] + N[7] * v[5], N[2] * v[3] + N[5] * v[4] + N[8] * v[5]));
        if (det < 0) wn[k] = vmul(wn[k], -1);
        uv[k][0] = v[6]; uv[k][1] = v[7];
      }
      V3 fn = vcross(vsub(wp[1], wp[0]), vsub(wp[2], wp[0]));
      if (det < 0) fn = vmul(fn, -1);                    /* (a mirroring map turns the winding over) */
      if (in_sun && push_tri(ha, hn, hc)) {                /* the sun sees both sides: a thin wall still casts */
        STri *s = &(*ha)[*hn - 1]; float minx = 1e30f, miny = 1e30f, maxx = -1e30f, maxy = -1e30f;
        for (int k = 0; k < 3; k++) {
          V3 q = vsub(wp[k], sh.c);
          s->x[k] = (vdot(q, sh.r) + sh.half) / sh.texel; s->y[k] = (sh.half - vdot(q, sh.u)) / sh.texel; s->iz[k] = vdot(q, sh.l);
          minx = fminf_(minx, s->x[k]); maxx = fmaxf_(maxx, s->x[k]); miny = fminf_(miny, s->y[k]); maxy = fmaxf_(maxy, s->y[k]);
        }
        if (maxx < 0 || maxy < 0 || minx >= SM || miny >= SM) (*hn)--;
        else { s->x0 = minx < 0 ? 0 : (int)minx; s->y0 = miny < 0 ? 0 : (int)miny; s->x1 = maxx >= SM ? SM - 1 : (int)maxx; s->y1 = maxy >= SM ? SM - 1 : (int)maxy; }
      }
      if (!in_view || vdot(fn, vsub(cam.c, wp[0])) <= 0) continue;   /* (its back: not drawn) */
      CV cv[3];
      for (int k = 0; k < 3; k++) { V3 q = vsub(wp[k], cam.c); cv[k].p = v3(vdot(q, cam.r), vdot(q, cam.u), vdot(q, cam.f)); cv[k].n = wn[k]; cv[k].u = uv[k][0]; cv[k].v = uv[k][1]; }
      clip_near(cv, mat);
    }
  }
}

/* rows are rasterised in bands, each band by one thread: every triangle is tried against it, and only its rows drawn */
#define BAND 16
static void raster_band(void *ctx, int band) {
  (void)ctx;
  int y0b = band * BAND, y1b = y0b + BAND - 1; if (y1b >= cam.h) y1b = cam.h - 1;
  for (int ti = 0; ti < nstris; ti++) {
    const STri *t = &stris[ti];
    if (t->y1 < y0b || t->y0 > y1b) continue;
    int ya = t->y0 > y0b ? t->y0 : y0b, yb = t->y1 < y1b ? t->y1 : y1b;
    float area = (t->x[1] - t->x[0]) * (t->y[2] - t->y[0]) - (t->y[1] - t->y[0]) * (t->x[2] - t->x[0]);
    float ia = 1.0f / area;
    /* barycentric weights as planes in x and y: w_k(x, y) = A_k x + B_k y + C_k */
    float A[3], B[3], C[3];
    for (int k = 0; k < 3; k++) {
      int i = (k + 1) % 3, j = (k + 2) % 3;
      A[k] = (t->y[i] - t->y[j]) * ia; B[k] = (t->x[j] - t->x[i]) * ia; C[k] = (t->x[i] * t->y[j] - t->x[j] * t->y[i]) * ia;
    }
    for (int y = ya; y <= yb; y++) {
      float py = (float)y + 0.5f;
      /* the span of this row inside all three edges */
      float xl = (float)t->x0, xr = (float)t->x1 + 1;
      for (int k = 0; k < 3; k++) {
        float c0 = B[k] * py + C[k];
        if (A[k] > 1e-12f) { float x = -c0 / A[k]; if (x > xl) xl = x; }
        else if (A[k] < -1e-12f) { float x = -c0 / A[k]; if (x < xr) xr = x; }
        else if (c0 < 0) { xl = 1; xr = 0; }
      }
      int xa = (int)ceilf(xl - 0.5f), xb = (int)ceilf(xr - 0.5f) - 1;
      if (xa < t->x0) xa = t->x0;
      if (xb > t->x1) xb = t->x1;
      GPix *row = gbuf + (size_t)y * cam.w;
      for (int x = xa; x <= xb; x++) {
        float px = (float)x + 0.5f;
        float w0 = A[0] * px + B[0] * py + C[0], w1 = A[1] * px + B[1] * py + C[1], w2 = 1 - w0 - w1;
        if (w0 < -1e-4f || w1 < -1e-4f || w2 < -1e-4f) continue;
        float iz = w0 * t->iz[0] + w1 * t->iz[1] + w2 * t->iz[2];
        if (iz <= 0) continue;
        float z = 1.0f / iz;
        GPix *g = &row[x];
        if (g->mat >= 0 && g->z <= z) continue;
        g->z = z; g->mat = t->mat;
        g->nx = (w0 * t->n[0][0] + w1 * t->n[1][0] + w2 * t->n[2][0]) * z;
        g->ny = (w0 * t->n[0][1] + w1 * t->n[1][1] + w2 * t->n[2][1]) * z;
        g->nz = (w0 * t->n[0][2] + w1 * t->n[1][2] + w2 * t->n[2][2]) * z;
        g->u = (w0 * t->uv[0][0] + w1 * t->uv[1][0] + w2 * t->uv[2][0]) * z;
        g->v = (w0 * t->uv[0][1] + w1 * t->uv[1][1] + w2 * t->uv[2][1]) * z;
      }
    }
  }
}
/* the sun's map, the same way: depth along the sun's direction, the largest (nearest the sun) kept */
typedef struct { float *map; const STri *tris; int n, clear; float *copy; int band0; } ShJob;   /* copy: the band, once drawn, also there */
static void shadow_band(void *ctx, int band) {
  const ShJob *J = ctx; float *smap = J->map;
  band += J->band0;
  int y0b = band * BAND, y1b = y0b + BAND - 1; if (y1b >= SM) y1b = SM - 1;
  if (J->clear) for (int y = y0b; y <= y1b; y++) for (int x = 0; x < SM; x++) smap[(size_t)y * SM + x] = -1e30f;
  for (int ti = 0; ti < J->n; ti++) {
    const STri *t = &J->tris[ti];
    if (t->y1 < y0b || t->y0 > y1b) continue;
    int ya = t->y0 > y0b ? t->y0 : y0b, yb = t->y1 < y1b ? t->y1 : y1b;
    float area = (t->x[1] - t->x[0]) * (t->y[2] - t->y[0]) - (t->y[1] - t->y[0]) * (t->x[2] - t->x[0]);
    if (fabsf(area) < 1e-12f) continue;
    float ia = 1.0f / area, A[3], B[3], C[3];
    for (int k = 0; k < 3; k++) {
      int i = (k + 1) % 3, j = (k + 2) % 3;
      A[k] = (t->y[i] - t->y[j]) * ia; B[k] = (t->x[j] - t->x[i]) * ia; C[k] = (t->x[i] * t->y[j] - t->x[j] * t->y[i]) * ia;
    }
    for (int y = ya; y <= yb; y++) {
      float py = (float)y + 0.5f, xl = (float)t->x0, xr = (float)t->x1 + 1;
      for (int k = 0; k < 3; k++) {
        float c0 = B[k] * py + C[k];
        if (A[k] > 1e-12f) { float xx = -c0 / A[k]; if (xx > xl) xl = xx; }
        else if (A[k] < -1e-12f) { float xx = -c0 / A[k]; if (xx < xr) xr = xx; }
        else if (c0 < 0) { xl = 1; xr = 0; }
      }
      int xa = (int)ceilf(xl - 0.5f), xb = (int)ceilf(xr - 0.5f) - 1;
      if (xa < t->x0) xa = t->x0;
      if (xb > t->x1) xb = t->x1;
      float *row = smap + (size_t)y * SM;
      for (int x = xa; x <= xb; x++) {
        float px = (float)x + 0.5f;
        float w0 = A[0] * px + B[0] * py + C[0], w1 = A[1] * px + B[1] * py + C[1], w2 = 1 - w0 - w1;
        if (w0 < -1e-4f || w1 < -1e-4f || w2 < -1e-4f) continue;
        float d = w0 * t->iz[0] + w1 * t->iz[1] + w2 * t->iz[2];
        if (d > row[x]) row[x] = d;
      }
    }
  }
  if (J->copy) memcpy(J->copy + (size_t)y0b * SM, smap + (size_t)y0b * SM, sizeof *smap * (size_t)(y1b - y0b + 1) * SM);
}

/* ---------------- shading ---------------- */
static int same_draw(const Draw *a, const Draw *b) { return a->mesh == b->mesh && !memcmp(a->m, b->m, sizeof a->m); }
/* which draws stand still (as they were last frame -- in order, some may have come or gone), and whether the kept map
   holds exactly those, from where the sun's box is now */
static int classify_draws(void) {
  if (cdstat < ndraws + 1) { unsigned char *d = realloc(dstat, (size_t)ndraws + 1); if (!d) return 1; dstat = d; cdstat = ndraws + 1; }
  int j = 0, nstill = 0, same = st_ok && st_sm == SM && st_gen == mesh_gen && !memcmp(&st_c, &sh.c, sizeof st_c) && !memcmp(&st_l, &sh.l, sizeof st_l);
  for (int d = 0; d < ndraws; d++) {
    int k = j; while (k < nprev_draws && !same_draw(&draws[d], &prev_draws[k])) k++;
    dstat[d] = k < nprev_draws;
    if (dstat[d]) { j = k + 1; if (same && (nstill >= nst_draws || !same_draw(&draws[d], &st_draws[nstill]))) same = 0; nstill++; }
  }
  if (nstill != nst_draws) same = 0;
  if (cprev_draws < ndraws) { Draw *p = realloc(prev_draws, sizeof *p * (size_t)ndraws); if (p) { prev_draws = p; cprev_draws = ndraws; } }
  if (cprev_draws >= ndraws) { memcpy(prev_draws, draws, sizeof *draws * (size_t)ndraws); nprev_draws = ndraws; } else nprev_draws = 0;
  return !same;
}
static V3 sky_color(V3 d) {
  float y = d.y;
  V3 c;
  if (y >= 0) { float t = sqrtf(fsat(y)); c = vadd(vmul(view.horizon, 1 - t), vmul(view.zenith, t)); }
  else { float t = fsat(-y * 4); c = vadd(vmul(view.horizon, 1 - t), vmul(view.ground, t)); }
  float s = vdot(d, view.sun_dir);
  if (s > 0) {                                                      /* the sun's glow, and its disc */
    float s2 = s * s, s4 = s2 * s2, s8 = s4 * s4, s64 = s8 * s8; s64 *= s64; s64 *= s64;   /* (s^8, s^64: squarings, not powf) */
    float glow = s64 * 0.6f + s8 * 0.15f;
    c = vadd(c, vmul(view.sun_col, glow));
    if (s > 0.9995f) c = vadd(c, vmul(view.sun_col, 8.0f));
  }
  return c;
}
static float shadow_at(V3 p, V3 n) {
  V3 q = vsub(vadd(p, vmul(n, sh.texel * 1.5f)), sh.c);
  float fx = (vdot(q, sh.r) + sh.half) / sh.texel - 0.5f, fy = (sh.half - vdot(q, sh.u)) / sh.texel - 0.5f, d = vdot(q, sh.l) + sh.texel * 1.5f;
  if (fx < 0 || fy < 0 || fx >= SM - 1 || fy >= SM - 1) return 1;
  int ix = (int)fx, iy = (int)fy; float tx = fx - (float)ix, ty = fy - (float)iy;
  /* 3x3 comparisons, each bilinear: a soft edge a few texels wide */
  float lit = 0;
  for (int j = -1; j <= 1; j++) for (int i = -1; i <= 1; i++) {
    int x = ix + i, y = iy + j;
    if (x < 0 || y < 0 || x + 1 >= SM || y + 1 >= SM) { lit += 1; continue; }
    const float *s = smap + (size_t)y * SM + x;
    float a = s[0] > d ? 0.f : 1.f, b = s[1] > d ? 0.f : 1.f, c = s[SM] > d ? 0.f : 1.f, e = s[SM + 1] > d ? 0.f : 1.f;
    lit += (a * (1 - tx) + b * tx) * (1 - ty) + (c * (1 - tx) + e * tx) * ty;
  }
  return lit / 9.0f;
}
/* the light field's irradiance at p (normal n): the eight probes around it, the ones behind the surface and inside walls
   weighted down, the SH of what is left evaluated for n */
static V3 lf_irradiance(V3 p, V3 n) {
  V3 q = vmul(vsub(vadd(p, vmul(n, lf.sp * 0.25f)), lf.o), 1.0f / lf.sp);
  float fx = fminf_(fmaxf_(q.x, 0), (float)(lf.nx - 1)), fy = fminf_(fmaxf_(q.y, 0), (float)(lf.ny - 1)), fz = fminf_(fmaxf_(q.z, 0), (float)(lf.nz - 1));
  int ix = (int)fx, iy = (int)fy, iz = (int)fz;
  if (ix >= lf.nx - 1) ix = lf.nx > 1 ? lf.nx - 2 : 0;
  if (iy >= lf.ny - 1) iy = lf.ny > 1 ? lf.ny - 2 : 0;
  if (iz >= lf.nz - 1) iz = lf.nz > 1 ? lf.nz - 2 : 0;
  float tx = fx - (float)ix, ty = fy - (float)iy, tz = fz - (float)iz;
  float acc[27] = { 0 }, wsum = 0;
  for (int k = 0; k < 8; k++) {
    int dx = k & 1, dy = k >> 1 & 1, dz = k >> 2 & 1;
    int x = ix + dx, y = iy + dy, z = iz + dz;
    if (x >= lf.nx) x = lf.nx - 1;
    if (y >= lf.ny) y = lf.ny - 1;
    if (z >= lf.nz) z = lf.nz - 1;
    int pi = (z * lf.ny + y) * lf.nx + x;
    float w = (dx ? tx : 1 - tx) * (dy ? ty : 1 - ty) * (dz ? tz : 1 - tz);
    V3 pp = v3(lf.o.x + (float)x * lf.sp, lf.o.y + (float)y * lf.sp, lf.o.z + (float)z * lf.sp);
    V3 dir = vsub(pp, p); float dl = sqrtf(vdot(dir, dir));
    float facing = dl > 1e-4f ? (vdot(dir, n) / dl + 1) * 0.5f : 1;
    w *= facing * facing + 0.05f;
    w *= lf.valid[pi];
    if (w <= 1e-6f) continue;
    const float *c = lf.c + (size_t)pi * 27;
    for (int i = 0; i < 27; i++) acc[i] += c[i] * w;
    wsum += w;
  }
  if (wsum <= 1e-6f) return v3(0, 0, 0);
  float b[9]; sh_basis(n, b);
  float r = 0, g = 0, bl = 0;
  for (int i = 0; i < 9; i++) { r += acc[i] * b[i]; g += acc[9 + i] * b[i]; bl += acc[18 + i] * b[i]; }
  float iw = 1.0f / wsum;
  return v3(fmaxf_(r * iw, 0), fmaxf_(g * iw, 0), fmaxf_(bl * iw, 0));
}
/* without a light field: the sky above and the ground below, as a hemisphere */
static V3 hemi_irradiance(V3 n) {
  float t = n.y * 0.5f + 0.5f;
  return vadd(vmul(vmul(vadd(view.zenith, view.horizon), 0.5f), t), vmul(vmul(view.ground, 0.6f), 1 - t));
}
static V3 tex_sample(const Texture *t, float u, float v, float lod) {
  if (lod < 0) lod = 0;
  int l = (int)lod; if (l >= t->nlev) l = t->nlev - 1;
  int w = t->w >> l, h = t->h >> l; if (w < 1) w = 1; if (h < 1) h = 1;
  const float *p = t->lev[l];
  float fx = (u - floorf(u)) * (float)w - 0.5f, fy = (v - floorf(v)) * (float)h - 0.5f;
  int x0 = (int)floorf(fx), y0 = (int)floorf(fy); float tx = fx - (float)x0, ty = fy - (float)y0;
  int x1 = x0 + 1, y1 = y0 + 1;
  x0 = ((x0 % w) + w) % w; x1 = ((x1 % w) + w) % w; y0 = ((y0 % h) + h) % h; y1 = ((y1 % h) + h) % h;
  const float *a = p + (y0 * w + x0) * 3, *b = p + (y0 * w + x1) * 3, *c = p + (y1 * w + x0) * 3, *d = p + (y1 * w + x1) * 3;
  V3 r;
  r.x = (a[0] * (1 - tx) + b[0] * tx) * (1 - ty) + (c[0] * (1 - tx) + d[0] * tx) * ty;
  r.y = (a[1] * (1 - tx) + b[1] * tx) * (1 - ty) + (c[1] * (1 - tx) + d[1] * tx) * ty;
  r.z = (a[2] * (1 - tx) + b[2] * tx) * (1 - ty) + (c[2] * (1 - tx) + d[2] * tx) * ty;
  return r;
}
static const Material default_mat = { { 0.7f, 0.7f, 0.7f }, { 0, 0, 0 }, -1, 0.1f, 16, 1, 1 };
/* the surface at a pixel: where it is, and its normal facing the eye */
static void surf_at(const GPix *g, V3 dir, V3 *p, V3 *n) {
  *p = vadd(cam.c, vmul(dir, g->z));
  *n = vnorm(v3(g->nx, g->ny, g->nz));
  if (vdot(*n, dir) > 0) *n = vmul(*n, -1);                         /* (seen from behind: lit as its front) */
}
/* two pixels of one smooth surface: the same material, nearly the same depth and normal */
static int same_surf(const GPix *a, const GPix *b) {
  if (a->mat != b->mat || fabsf(a->z - b->z) > 0.03f * a->z) return 0;
  float d = a->nx * b->nx + a->ny * b->ny + a->nz * b->nz;
  return d > 0 && d * d > 0.81f * (a->nx * a->nx + a->ny * a->ny + a->nz * a->nz) * (b->nx * b->nx + b->ny * b->ny + b->nz * b->nz);
}
static void shade_row(void *ctx, int y) {
  (void)ctx;
  float *out = hdr + (size_t)y * cam.w * 3;
  const GPix *row = gbuf + (size_t)y * cam.w;
  float vy = (cam.cy - ((float)y + 0.5f)) / cam.focal;
  /* THE LIGHT FIELD AT HALF THE COLUMNS.  Its light is soft -- eight probes two units apart, blended -- and the
     lookup was half of shading a pixel.  So it is looked up at the even pixels first (kept in the row's output until
     each is shaded), and an odd pixel between two of the same surface takes their mean; at an edge it looks up its
     own. */
  const float *tc = sp_on ? sp_tc + (size_t)y * cam.w * 4 : NULL;
  if (lf.on)
    for (int x = 0; x < cam.w; x += 2) {
      const GPix *g = &row[x];
      if (g->mat < 0) continue;
      if (tc && tc[x * 4] <= 0 && (x == 0 || tc[x * 4 - 4] <= 0) && (x + 1 >= cam.w || tc[x * 4 + 4] <= 0)) continue;   /* (none of the three seen) */
      float vx = (((float)x + 0.5f) - cam.cx) / cam.focal;
      V3 p, n; surf_at(g, vadd(cam.f, vadd(vmul(cam.r, vx), vmul(cam.u, vy))), &p, &n);
      V3 e = lf_irradiance(p, n);
      out[x * 3] = e.x; out[x * 3 + 1] = e.y; out[x * 3 + 2] = e.z;
    }
  V3 prev = v3(0, 0, 0);                                            /* (the last even pixel's, which its output no longer holds) */
  for (int x = 0; x < cam.w; x++) {
    float vx = (((float)x + 0.5f) - cam.cx) / cam.focal;
    V3 dir = vadd(cam.f, vadd(vmul(cam.r, vx), vmul(cam.u, vy)));   /* (z = 1 along it) */
    const GPix *g = &row[x];
    V3 c;
    if (tc && tc[x * 4] <= 0) {                                     /* (the splats cover it: their light alone) */
      if (lf.on && !(x & 1) && g->mat >= 0) prev = v3(out[x * 3], out[x * 3 + 1], out[x * 3 + 2]);
      out[x * 3] = tc[x * 4 + 1]; out[x * 3 + 1] = tc[x * 4 + 2]; out[x * 3 + 2] = tc[x * 4 + 3];
      continue;
    }
    if (g->mat < 0) c = sky_color(vnorm(dir));
    else {
      const Material *m = g->mat < nmats && mats[g->mat].set ? &mats[g->mat] : &default_mat;
      V3 p, n; surf_at(g, dir, &p, &n);
      V3 vd = vnorm(dir);
      V3 alb = m->albedo;
      if (m->tex >= 0 && m->tex < ntexs && texs[m->tex].nlev) {
        const Texture *t = &texs[m->tex];
        /* the level of detail from how far the texture moves between this pixel and its neighbours */
        float du = 0, dv = 0;
        const GPix *nb = x + 1 < cam.w ? &row[x + 1] : x > 0 ? &row[x - 1] : g;
        const GPix *nd = y + 1 < cam.h ? g + cam.w : y > 0 ? g - cam.w : g;
        if (nb->mat == g->mat) { du = fmaxf_(du, fabsf(nb->u - g->u)); dv = fmaxf_(dv, fabsf(nb->v - g->v)); }
        if (nd->mat == g->mat) { du = fmaxf_(du, fabsf(nd->u - g->u)); dv = fmaxf_(dv, fabsf(nd->v - g->v)); }
        float span = fmaxf_(du * (float)t->w, dv * (float)t->h) * m->uvs;
        float lod = span > 1 ? log2f(span) : 0;
        alb = vmulv(alb, tex_sample(t, g->u * m->uvs, g->v * m->uvs, lod));
      }
      V3 diffuse;
      if (!lf.on) diffuse = hemi_irradiance(n);
      else if (!(x & 1)) diffuse = prev = v3(out[x * 3], out[x * 3 + 1], out[x * 3 + 2]);
      else if (x + 1 < cam.w && same_surf(g, g - 1) && same_surf(g, g + 1))
        diffuse = vmul(vadd(prev, v3(out[x * 3 + 3], out[x * 3 + 4], out[x * 3 + 5])), 0.5f);
      else diffuse = lf_irradiance(p, n);
      V3 spec = v3(0, 0, 0);
      float ndl = vdot(n, view.sun_dir);
      if (ndl > 0) {
        float s = shadow_at(p, n);
        if (s > 0) {
          diffuse = vadd(diffuse, vmul(view.sun_col, ndl * s));
          if (m->spec > 0) {
            V3 h = vnorm(vsub(view.sun_dir, vd));
            float nh = vdot(n, h);
            if (nh > 0) spec = vadd(spec, vmul(view.sun_col, m->spec * powf(nh, m->shin) * ndl * s * (m->shin + 8) / 25.0f));
          }
        }
      }
      for (int i = 0; i < nlights; i++) {
        const PLight *L = &lights[i];
        V3 d = vsub(L->p, p); float d2 = vdot(d, d), r2 = L->r * L->r;
        if (d2 >= r2) continue;
        float dl = sqrtf(d2); V3 ld = vmul(d, 1.0f / fmaxf_(dl, 1e-4f));
        float nl = vdot(n, ld); if (nl <= 0) continue;
        float f = 1 - (d2 * d2) / (r2 * r2); float att = f * f / (d2 + 1);
        diffuse = vadd(diffuse, vmul(L->c, nl * att));
        if (m->spec > 0) {
          V3 h = vnorm(vsub(ld, vd)); float nh = vdot(n, h);
          if (nh > 0) spec = vadd(spec, vmul(L->c, m->spec * powf(nh, m->shin) * nl * att * (m->shin + 8) / 25.0f));
        }
      }
      c = vadd(vadd(vmulv(alb, diffuse), spec), m->emit);
      if (view.fog > 0) {                                           /* fog, lit toward the sun */
        float dist = g->z * sqrtf(vdot(dir, dir));
        float f = expf(-view.fog * dist);
        float sw = fmaxf_(vdot(vd, view.sun_dir), 0); sw *= sw; sw *= sw; float sunward = sw * sw;
        V3 fc = vadd(view.fog_col, vmul(view.sun_col, sunward * 0.25f));
        c = vadd(vmul(c, f), vmul(fc, 1 - f));
      }
    }
    if (tc) { float T = tc[x * 4]; c = v3(tc[x * 4 + 1] + T * c.x, tc[x * 4 + 2] + T * c.y, tc[x * 4 + 3] + T * c.z); }
    out[x * 3] = c.x; out[x * 3 + 1] = c.y; out[x * 3 + 2] = c.z;
  }
}

/* ---------------- bloom and the tone curve ---------------- */
static float *bl_a, *bl_b; static size_t bl_cap; static int BW, BH;
static void bloom_down(void *ctx, int y) {
  (void)ctx;
  for (int x = 0; x < BW; x++) {
    float s[3] = { 0, 0, 0 };
    for (int j = 0; j < 4; j++) {
      int yy = y * 4 + j; if (yy >= cam.h) yy = cam.h - 1;
      for (int i = 0; i < 4; i++) {
        int xx = x * 4 + i; if (xx >= cam.w) xx = cam.w - 1;
        const float *p = hdr + ((size_t)yy * cam.w + xx) * 3;
        float l = fmaxf_(p[0], fmaxf_(p[1], p[2]));
        float k = l > 1 ? (l - 1) / l : 0;                          /* (what is past white) */
        s[0] += p[0] * k; s[1] += p[1] * k; s[2] += p[2] * k;
      }
    }
    float *o = bl_a + ((size_t)y * BW + x) * 3; o[0] = s[0] / 16; o[1] = s[1] / 16; o[2] = s[2] / 16;
  }
}
static const float GK[7] = { 0.0702f, 0.1311f, 0.1907f, 0.2160f, 0.1907f, 0.1311f, 0.0702f };
static void blur_h(void *ctx, int y) {
  (void)ctx;
  for (int x = 0; x < BW; x++) {
    float s[3] = { 0, 0, 0 };
    for (int k = -3; k <= 3; k++) { int xx = x + k * 2; xx = xx < 0 ? 0 : xx >= BW ? BW - 1 : xx; const float *p = bl_a + ((size_t)y * BW + xx) * 3; for (int c = 0; c < 3; c++) s[c] += p[c] * GK[k + 3]; }
    float *o = bl_b + ((size_t)y * BW + x) * 3; o[0] = s[0]; o[1] = s[1]; o[2] = s[2];
  }
}
static void blur_v(void *ctx, int y) {
  (void)ctx;
  for (int x = 0; x < BW; x++) {
    float s[3] = { 0, 0, 0 };
    for (int k = -3; k <= 3; k++) { int yy = y + k * 2; yy = yy < 0 ? 0 : yy >= BH ? BH - 1 : yy; const float *p = bl_b + ((size_t)yy * BW + x) * 3; for (int c = 0; c < 3; c++) s[c] += p[c] * GK[k + 3]; }
    float *o = bl_a + ((size_t)y * BW + x) * 3; o[0] = s[0]; o[1] = s[1]; o[2] = s[2];
  }
}
#define TONE_N 4096
#define TONE_MAX 16.0f
static uint8_t tone[TONE_N + 1]; static int tone_ok;
static void tone_init(void) {
  if (tone_ok) return;
  for (int i = 0; i <= TONE_N; i++) {
    float x = (float)i / TONE_N * TONE_MAX;
    float y = (x * (2.51f * x + 0.03f)) / (x * (2.43f * x + 0.59f) + 0.14f);    /* ACES, fitted (Narkowicz) */
    y = fsat(y);
    y = y <= 0.0031308f ? y * 12.92f : 1.055f * powf(y, 1 / 2.4f) - 0.055f;   /* and the sRGB curve */
    tone[i] = (uint8_t)(fsat(y) * 255.0f + 0.5f);
  }
  tone_ok = 1;
}
static uint32_t *out_fb; static int out_W, out_X, out_Y;
static inline uint8_t tone_of(float v) {
  float k = v * view.exposure * (TONE_N / TONE_MAX);
  if (!(k > 0)) return tone[0];
  if (k >= TONE_N) return tone[TONE_N];
  return tone[(int)k];
}
static void tone_row(void *ctx, int y) {
  (void)ctx;
  uint32_t *o = out_fb + (size_t)(out_Y + y) * out_W + out_X;
  const float *p = hdr + (size_t)y * cam.w * 3;
  float fy = ((float)y + 0.5f) / 4 - 0.5f; int y0 = (int)floorf(fy); float ty = fy - (float)y0; int y1 = y0 + 1;
  if (y0 < 0) y0 = 0;
  if (y1 >= BH) y1 = BH - 1;
  if (y0 >= BH) y0 = BH - 1;
  for (int x = 0; x < cam.w; x++) {
    float r = p[x * 3], g = p[x * 3 + 1], b = p[x * 3 + 2];
    if (view.bloom > 0 && BW > 0) {
      float fx = ((float)x + 0.5f) / 4 - 0.5f; int x0 = (int)floorf(fx); float tx = fx - (float)x0; int x1 = x0 + 1;
      if (x0 < 0) x0 = 0;
      if (x1 >= BW) x1 = BW - 1;
      if (x0 >= BW) x0 = BW - 1;
      const float *a = bl_a + ((size_t)y0 * BW + x0) * 3, *bb = bl_a + ((size_t)y0 * BW + x1) * 3, *c = bl_a + ((size_t)y1 * BW + x0) * 3, *d = bl_a + ((size_t)y1 * BW + x1) * 3;
      float k = view.bloom;
      r += k * ((a[0] * (1 - tx) + bb[0] * tx) * (1 - ty) + (c[0] * (1 - tx) + d[0] * tx) * ty);
      g += k * ((a[1] * (1 - tx) + bb[1] * tx) * (1 - ty) + (c[1] * (1 - tx) + d[1] * tx) * ty);
      b += k * ((a[2] * (1 - tx) + bb[2] * tx) * (1 - ty) + (c[2] * (1 - tx) + d[2] * tx) * ty);
    }
    o[x] = (uint32_t)tone_of(r) << 16 | (uint32_t)tone_of(g) << 8 | tone_of(b);
  }
}
static void clear_row(void *ctx, int y) {
  (void)ctx;
  GPix *g = gbuf + (size_t)y * cam.w;
  for (int x = 0; x < cam.w; x++) { g[x].mat = -1; g[x].z = 1e30f; }
}

/* ---------------- the splats, every render ---------------- */
/* 1. each splat drawn is lit (the light field's part kept from frame to frame), moved into the view, and its
      covariance carried onto the screen (the EWA splatting of Zwicker et al.: the projection made affine at the
      centre) -- a 2D Gaussian, kept as its inverse (the conic) and a reach of three deviations;
   2. those in view are sorted by depth, nearest first (ties by the splat's number: the picture is the same every run,
      whatever the threads), and each is listed in every 16x16 tile it reaches, in that order;
   3. each tile is blended by one thread: per pixel, front to back, until what is left to see is under 1/255 or the
      next splat is behind the surface the meshes drew there -- which shows through what the splats leave of it. */
#define STILE 16
typedef struct { float x, y, ca, cb, cc, op, z, r, g, b; int x0, y0, x1, y1; } PSplat;   /* x0..y1: the pixels it reaches */
static PSplat *psp; static size_t cpsp;
static int *tile_start; static uint64_t *tile_list; static size_t ctile, ctlist; static int stw, sth;
static int *job_cnt; static size_t cjob_cnt;   /* (each job's count a tile, then its place in the tile's list) */
static int nsplat_vis, nsplat_culled; static size_t nsplat_ent;
typedef struct { int cloud, k0; } SpJob;    /* (job j's splats go to psp from j * SCHUNK) */
static SpJob *spj; static int cspj, nspj;
static void splat_light(void *ctx, int i) {
  Cloud *c = ctx; int e = (i + 1) * SCHUNK < c->n ? (i + 1) * SCHUNK : c->n;
  for (int k = i * SCHUNK; k < e; k++) c->s[k].irr = lf_irradiance(c->s[k].p, c->s[k].n);
}
/* what the frame's point lights give a splat, with a mesh's falloff.  A captured splat's normal has no side to it
   (two: lit from either), since a splat's thinnest axis points either way. */
static V3 splat_lamps(V3 p, V3 n, int two) {
  V3 e = v3(0, 0, 0);
  for (int i = 0; i < nlights; i++) {
    const PLight *L = &lights[i];
    V3 d = vsub(L->p, p); float d2 = vdot(d, d), r2 = L->r * L->r;
    if (d2 >= r2) continue;
    float nl = vdot(n, d) / fmaxf_(sqrtf(d2), 1e-4f);
    if (two) nl = fabsf(nl);
    if (nl <= 0) continue;
    float f = 1 - (d2 * d2) / (r2 * r2);
    e = vadd(e, vmul(L->c, nl * f * f / (d2 + 1)));
  }
  return e;
}
static void splat_project(void *ctx, int j) {
  (void)ctx;
  const Cloud *c = &clouds[spj[j].cloud];
  int k0 = spj[j].k0, k1 = k0 + SCHUNK < c->n ? k0 + SCHUNK : c->n;
  size_t off = (size_t)j * SCHUNK - (size_t)k0;   /* (splat k of the cloud: psp[off + k]) */
  float lim_x = 1.3f * cam.cx / cam.focal, lim_y = 1.3f * cam.cy / cam.focal;
  for (int k = k0; k < k1; k++) {
    const Splat *s = &c->s[k]; PSplat *o = &psp[off + (size_t)k];
    o->op = 0;
    V3 q = vsub(s->p, cam.c);
    float tz = vdot(q, cam.f);
    if (tz < 0.2f) continue;
    float tx = vdot(q, cam.r), ty = vdot(q, cam.u);
    float iz = 1.0f / tz;
    float px = cam.cx + tx * cam.focal * iz, py = cam.cy - ty * cam.focal * iz;
    /* the Jacobian of the projection at the centre (its slopes clamped a little past the view, as the paper's are),
       times the view's rotation: T, 2x3 */
    float ux = fminf_(fmaxf_(tx * iz, -lim_x), lim_x) * tz, uy = fminf_(fmaxf_(ty * iz, -lim_y), lim_y) * tz;
    float j00 = cam.focal * iz, j02 = -cam.focal * ux * iz * iz, j11 = -cam.focal * iz, j12 = cam.focal * uy * iz * iz;
    V3 t0 = vadd(vmul(cam.r, j00), vmul(cam.f, j02)), t1 = vadd(vmul(cam.u, j11), vmul(cam.f, j12));
    const float *C = s->cov;
    V3 c0 = v3(C[0] * t0.x + C[1] * t0.y + C[2] * t0.z, C[1] * t0.x + C[3] * t0.y + C[4] * t0.z, C[2] * t0.x + C[4] * t0.y + C[5] * t0.z);
    V3 c1 = v3(C[0] * t1.x + C[1] * t1.y + C[2] * t1.z, C[1] * t1.x + C[3] * t1.y + C[4] * t1.z, C[2] * t1.x + C[4] * t1.y + C[5] * t1.z);
    float a = vdot(t0, c0) + 0.3f, b = vdot(t0, c1), d = vdot(t1, c1) + 0.3f;   /* (+0.3: a pixel's own blur) */
    float det = a * d - b * b;
    if (!(det > 1e-12f)) continue;
    /* its reach: the box around the ellipse past which it adds less than 1/255 -- where op e^(-m/2) = 1/255, m the
       squared distance in deviations: three deviations for an opaque splat, fewer for a faint one, none for one too
       faint to show (seen edge on, a flat splat is wide and short) */
    float m2 = 2.0f * logf(255.0f * s->op);
    if (!(m2 > 0)) continue;
    float kr = m2 < 9.0f ? sqrtf(m2) : 3.0f;
    float rx = kr * sqrtf(a), ry = kr * sqrtf(d);
    if (px + rx < 0 || py + ry < 0 || px - rx >= (float)cam.w || py - ry >= (float)cam.h) continue;
    float id = 1.0f / det;
    o->x = px; o->y = py; o->ca = d * id; o->cb = -b * id; o->cc = a * id; o->z = tz;
    o->x0 = (int)fmaxf_(0, floorf(px - rx)); o->y0 = (int)fmaxf_(0, floorf(py - ry));
    o->x1 = (int)fminf_((float)(cam.w - 1), px + rx); o->y1 = (int)fminf_((float)(cam.h - 1), py + ry);
    if (c->baked) {                                                 /* the light it was seen in, from where it is seen */
      const float *w = c->w + (size_t)k * 9; float il = 1.0f / sqrtf(fmaxf_(vdot(q, q), 1e-12f));
      V3 vd = vmul(q, il);
      o->r = untone_of(s->alb.x + w[0] * vd.x + w[1] * vd.y + w[2] * vd.z);
      o->g = untone_of(s->alb.y + w[3] * vd.x + w[4] * vd.y + w[5] * vd.z);
      o->b = untone_of(s->alb.z + w[6] * vd.x + w[7] * vd.y + w[8] * vd.z);
      if (nlights) {             /* a lamp lights what was captured: the captured colour is taken for the surface's */
        V3 e = splat_lamps(s->p, s->n, 1);
        o->r += fmaxf_(s->alb.x + w[0] * vd.x + w[1] * vd.y + w[2] * vd.z, 0) * e.x;
        o->g += fmaxf_(s->alb.y + w[3] * vd.x + w[4] * vd.y + w[5] * vd.z, 0) * e.y;
        o->b += fmaxf_(s->alb.z + w[6] * vd.x + w[7] * vd.y + w[8] * vd.z, 0) * e.z;
      }
      o->op = s->op;
      continue;
    }
    /* its light: the light field's (or the sky's), the sun's through the shadow map, then the fog */
    V3 irr = lf.on ? s->irr : hemi_irradiance(s->n);
    float ndl = vdot(s->n, view.sun_dir);
    if (ndl > 0) { float sh_ = smap ? shadow_at(s->p, s->n) : 1; irr = vadd(irr, vmul(view.sun_col, ndl * sh_)); }
    if (nlights) irr = vadd(irr, splat_lamps(s->p, s->n, 0));
    V3 col = vmulv(s->alb, irr);
    if (view.fog > 0) {
      float dist = sqrtf(vdot(q, q)), f = expf(-view.fog * dist);
      V3 vd = vmul(q, 1.0f / fmaxf_(dist, 1e-6f));
      float sw = fmaxf_(vdot(vd, view.sun_dir), 0); sw *= sw; sw *= sw; float sunward = sw * sw;
      V3 fc = vadd(view.fog_col, vmul(view.sun_col, sunward * 0.25f));
      col = vadd(vmul(col, f), vmul(fc, 1 - f));
    }
    o->r = col.x; o->g = col.y; o->b = col.z; o->op = s->op;
  }
}
/* e^x for x in [-5.6, 0]: 2^(x log2 e), its whole part into the exponent's bits, its fraction a cubic (within 1e-4,
   which a 1/255 step does not see -- and the same on every machine, as expf need not be) */
static inline float fast_exp(float x) {
  float y = x * 1.44269504f; int i = (int)y; i -= (float)i > y; float f = y - (float)i;   /* (floor, without a call) */
  float p = 1.0f + f * (0.69583356f + f * (0.22606716f + f * 0.07809640f));
  int32_t e = (i + 127) << 23; float sc; memcpy(&sc, &e, 4);
  return p * sc;
}
/* four lanes at once (SSE here, SIMD128 in a page): GCC's and clang's vector types, selects by masks */
typedef float f4 __attribute__((vector_size(16)));
typedef int32_t i4 __attribute__((vector_size(16)));
static inline f4 f4sel(i4 m, f4 a, f4 b) { return (f4)((m & (i4)a) | (~m & (i4)b)); }
static inline f4 f4exp(f4 x) {                                     /* fast_exp, a lane each */
  f4 y = x * 1.44269504f; i4 i = __builtin_convertvector(y, i4);
  i += (i4)(__builtin_convertvector(i, f4) > y);                    /* (a true lane is -1: floor) */
  f4 f = y - __builtin_convertvector(i, f4);
  f4 p = 1.0f + f * (0.69583356f + f * (0.22606716f + f * 0.07809640f));
  return p * (f4)((i + 127) << 23);
}
static void splat_tile(void *ctx, int t) {
  (void)ctx;
  int s0 = tile_start[t], s1 = tile_start[t + 1];
  int x0 = (t % stw) * STILE, y0 = (t / stw) * STILE;
  int x1 = x0 + STILE < cam.w ? x0 + STILE : cam.w, y1 = y0 + STILE < cam.h ? y0 + STILE : cam.h;
  if (s0 == s1) {                                                   /* (no splat here: all of the surface shows) */
    for (int y = y0; y < y1; y++) for (int x = x0; x < x1; x++) { float *q = sp_tc + ((size_t)y * cam.w + x) * 4; q[0] = 1; q[1] = q[2] = q[3] = 0; }
    return;
  }
  /* the tile's pixels, splat by splat (nearest first): each splat over the rows it reaches, four pixels at a time --
     a pixel outside its box, all but covered, or nearer than it takes nothing from it -- and the tile done when every
     pixel is (looked at every 16 splats) */
  enum { NV = STILE / 4 };
  f4 T[STILE * NV], Z[STILE * NV], CR[STILE * NV], CG[STILE * NV], CB[STILE * NV];
  for (int k = 0; k < STILE * NV; k++) { T[k] = (f4){ 0, 0, 0, 0 }; Z[k] = T[k]; CR[k] = T[k]; CG[k] = T[k]; CB[k] = T[k]; }
  for (int y = y0; y < y1; y++) for (int x = x0; x < x1; x++) {
    int k = (y - y0) * STILE + (x - x0);
    const GPix *g = &gbuf[(size_t)y * cam.w + x];
    ((float *)Z)[k] = g->mat >= 0 ? g->z : 1e30f; ((float *)T)[k] = 1;
  }
  const i4 lane = { 0, 1, 2, 3 };
  const f4 lanef = { 0.5f, 1.5f, 2.5f, 3.5f };
  int live = 1;
  for (int e = s0; e < s1 && live; e++) {
    const PSplat *o = &psp[(uint32_t)tile_list[e]];
    int ya = o->y0 > y0 ? o->y0 : y0, yb = o->y1 < y1 - 1 ? o->y1 : y1 - 1;
    int xa = o->x0 > x0 ? o->x0 : x0, xb = o->x1 < x1 - 1 ? o->x1 : x1 - 1;
    int va = (xa - x0) / 4, vb = (xb - x0) / 4;
    float ca = -0.5f * o->ca, cb = -o->cb, cc = -0.5f * o->cc;
    f4 oz = (f4){ 0, 0, 0, 0 } + o->z;
    for (int y = ya; y <= yb; y++) {
      float dy = (float)y + 0.5f - o->y;
      float qy = cc * dy * dy, by = cb * dy;
      int row = (y - y0) * NV;
      for (int v = va; v <= vb; v++) {
        i4 open = (T[row + v] > 0.0f) & (oz < Z[row + v]);     /* (four pixels all covered, or all nearer: nothing to do) */
        if (!(open[0] | open[1] | open[2] | open[3])) continue;
        int xs = x0 + v * 4;
        i4 xi = lane + xs;
        f4 dx = lanef + ((float)xs - o->x);
        f4 pw = qy + dx * (ca * dx + by);
        i4 ok = (xi >= xa) & (xi <= xb) & (pw >= -5.6f) & open;
        pw = f4sel((i4)(pw > 0.0f), (f4){ 0, 0, 0, 0 }, pw);
        f4 al = o->op * f4exp(f4sel(ok, pw, (f4){ 0, 0, 0, 0 }));
        al = f4sel((i4)(al > 0.99f), (f4){ 0, 0, 0, 0 } + 0.99f, al);
        al = f4sel(ok & (al >= 1.0f / 255.0f), al, (f4){ 0, 0, 0, 0 });
        f4 tt = T[row + v], w = al * tt, nt = tt - w;
        CR[row + v] += o->r * w; CG[row + v] += o->g * w; CB[row + v] += o->b * w;
        T[row + v] = f4sel((i4)(nt < 1.0f / 255.0f), (f4){ 0, 0, 0, 0 }, nt);
      }
    }
    if ((e & 15) == 15) { i4 any = { 0, 0, 0, 0 }; for (int k = 0; k < STILE * NV; k++) any |= (i4)(T[k] > 0.0f); live = any[0] | any[1] | any[2] | any[3]; }
  }
  const float *Tf = (const float *)T, *Rf = (const float *)CR, *Gf = (const float *)CG, *Bf = (const float *)CB;
  for (int y = y0; y < y1; y++) {
    float *q = sp_tc + ((size_t)y * cam.w + x0) * 4;
    for (int x = x0; x < x1; x++, q += 4) {
      int k = (y - y0) * STILE + (x - x0);
      q[0] = Tf[k]; q[1] = Rf[k]; q[2] = Gf[k]; q[3] = Bf[k];
    }
  }
}
/* the splats of job j, counted into their tiles, then written into the lists (a tile's place taken atomically) */
static uint64_t *sk_a, *sk_b; static size_t csk; static int nsk;    /* (the splats seen: depth and number, sorted) */
static void splat_count(void *ctx, int j) {
  (void)ctx;
  int e0 = j * SCHUNK, e1 = e0 + SCHUNK < nsk ? e0 + SCHUNK : nsk;
  int *cnt = job_cnt + (size_t)j * (size_t)stw * (size_t)sth;
  memset(cnt, 0, sizeof *cnt * (size_t)stw * (size_t)sth);
  for (int e = e0; e < e1; e++) {
    const PSplat *o = &psp[(uint32_t)sk_a[e]];
    for (int ty = o->y0 / STILE; ty <= o->y1 / STILE; ty++) for (int tx = o->x0 / STILE; tx <= o->x1 / STILE; tx++) cnt[ty * stw + tx]++;
  }
}
static void splat_fill(void *ctx, int j) {
  (void)ctx;
  int e0 = j * SCHUNK, e1 = e0 + SCHUNK < nsk ? e0 + SCHUNK : nsk;
  int *at = job_cnt + (size_t)j * (size_t)stw * (size_t)sth;
  for (int e = e0; e < e1; e++) {
    const PSplat *o = &psp[(uint32_t)sk_a[e]];
    for (int ty = o->y0 / STILE; ty <= o->y1 / STILE; ty++) for (int tx = o->x0 / STILE; tx <= o->x1 / STILE; tx++)
      tile_list[at[ty * stw + tx]++] = sk_a[e];
  }
}
/* a radix pass of 8 bits over 64-bit keys: stable */
/* THE ORDER: the splats seen, keyed depth then number -- the depth's float bits over the splat's number (positive
   floats sort as their bits do), so the order is the same on any number of threads.  Gathered in jobs, each job
   counting its own and then writing where the jobs before it end; sorted by a stable radix sort of the depth's
   31 bits (the sign is never set) in three passes, each job counting and then placing its own share. */
#define RBITS 11
#define RBUCKETS (1 << RBITS)
typedef struct { uint64_t *a, *b; int n, jobs, shift; int *cnt; } Radix;
static void radix_count(void *ctx, int j) {
  Radix *r = ctx; int *c = r->cnt + (size_t)j * RBUCKETS;
  memset(c, 0, sizeof *c * RBUCKETS);
  for (size_t i = (size_t)r->n * j / r->jobs, e = (size_t)r->n * (j + 1) / r->jobs; i < e; i++) c[r->a[i] >> r->shift & (RBUCKETS - 1)]++;
}
static void radix_place(void *ctx, int j) {
  Radix *r = ctx; int *c = r->cnt + (size_t)j * RBUCKETS;
  for (size_t i = (size_t)r->n * j / r->jobs, e = (size_t)r->n * (j + 1) / r->jobs; i < e; i++) r->b[c[r->a[i] >> r->shift & (RBUCKETS - 1)]++] = r->a[i];
}
/* n keys of `a` sorted by their high words; the answer is in the array returned, a or b */
static uint64_t *sort_keys(uint64_t *a, uint64_t *b, int n) {
  static int *cnt; static int ccnt;
  Radix r = { a, b, n, nthreads(), 32, NULL };
  if (r.jobs > n / RBUCKETS) r.jobs = n / RBUCKETS > 0 ? n / RBUCKETS : 1;   /* (a job's share worth its buckets) */
  if (r.jobs > ccnt) { int *q = realloc(cnt, sizeof *q * RBUCKETS * (size_t)r.jobs); if (q) { cnt = q; ccnt = r.jobs; } }
  if (!cnt) return NULL;
  if (r.jobs > ccnt) r.jobs = ccnt;
  r.cnt = cnt;
  for (r.shift = 32; r.shift < 63; r.shift += RBITS) {
    par_for(r.jobs, radix_count, &r);
    int at = 0;                                   /* (bucket by bucket, job by job: stable) */
    for (int v = 0; v < RBUCKETS; v++) for (int j = 0; j < r.jobs; j++) { int *c = &cnt[(size_t)j * RBUCKETS + v]; int k = *c; *c = at; at += k; }
    par_for(r.jobs, radix_place, &r);
    uint64_t *t = r.a; r.a = r.b; r.b = t;
  }
  return r.a;
}
static int *gat; static int cgat;                                    /* (each gathering job's count, then its start) */
static void gather_count(void *ctx, int j) {
  (void)ctx;
  const Cloud *c = &clouds[spj[j].cloud];
  int k0 = spj[j].k0, k1 = k0 + SCHUNK < c->n ? k0 + SCHUNK : c->n, m = 0;
  size_t off = (size_t)j * SCHUNK - (size_t)k0;
  for (int k = k0; k < k1; k++) m += psp[off + (size_t)k].op > 0;
  gat[j] = m;
}
static void gather_keys(void *ctx, int j) {
  (void)ctx;
  const Cloud *c = &clouds[spj[j].cloud];
  int k0 = spj[j].k0, k1 = k0 + SCHUNK < c->n ? k0 + SCHUNK : c->n, at = gat[j];
  size_t off = (size_t)j * SCHUNK - (size_t)k0;
  for (int k = k0; k < k1; k++) {
    const PSplat *o = &psp[off + (size_t)k];
    if (o->op <= 0) continue;
    uint32_t zb; memcpy(&zb, &o->z, 4);
    sk_a[at++] = (uint64_t)zb << 32 | (uint32_t)(off + (size_t)k);
  }
}
static void splats_render(void) {
  nsplat_vis = 0; nsplat_culled = 0; nsplat_ent = 0; sp_on = 0;
  if (!nsdraws) return;
  size_t np = (size_t)cam.w * cam.h;
  if (np > sp_cap) { float *q = realloc(sp_tc, sizeof *q * 4 * np); if (!q) return; sp_tc = q; sp_cap = np; }
  stw = (cam.w + STILE - 1) / STILE; sth = (cam.h + STILE - 1) / STILE;
  /* the jobs: each cloud drawn, in chunks; the light field's part of each cloud's light, when it is stale */
  size_t total = 0; nspj = 0;
  for (int d = 0; d < nsdraws; d++) {
    int id = sdraws[d];
    if (id < 0 || id >= nclouds || !clouds[id].s || !clouds[id].n) continue;
    Cloud *c = &clouds[id];
    if (lf.on && !c->baked && c->lit != lf_gen) { par_for((c->n + SCHUNK - 1) / SCHUNK, splat_light, c); c->lit = lf_gen; }
    int nj = (c->n + SCHUNK - 1) / SCHUNK;
    if (!grow((void **)&spj, &cspj, nspj + nj, sizeof *spj)) return;
    /* a job whose bounds are wholly behind the camera, or past a side of the view, is not made */
    float tx_ = cam.cx / cam.focal, ty_ = cam.cy / cam.focal, kx = sqrtf(1 + tx_ * tx_), ky = sqrtf(1 + ty_ * ty_);
    for (int k = 0; k < nj; k++) {
      if (c->jb) {
        const float *b = c->jb + k * 4; V3 q = vsub(v3(b[0], b[1], b[2]), cam.c); float r = b[3];
        float tz = vdot(q, cam.f), tx = vdot(q, cam.r), ty = vdot(q, cam.u);
        if (tz < 0.2f - r || fabsf(tx) - tz * tx_ > r * kx || fabsf(ty) - tz * ty_ > r * ky) { nsplat_culled++; continue; }
      }
      spj[nspj].cloud = id; spj[nspj].k0 = k * SCHUNK; nspj++;
    }
    total = (size_t)nspj * SCHUNK;
  }
  if (!nspj) return;
  if (total > cpsp) { PSplat *q = realloc(psp, sizeof *q * total); if (!q) return; psp = q; cpsp = total; }
  par_for(nspj, splat_project, NULL);
  /* THE SPLATS SEEN, BY DEPTH: a key each, its depth's bits over its number (so ties go by number, and the order is
     the same whatever the threads), sorted by a radix sort of the depth's 32 bits.  Then THE TILES' LISTS, in
     parallel: each job counts its share of the sorted splats into the tiles they reach (its own counts), the counts
     are summed into where each tile's list starts and where in it each job's splats go -- job by job, so each list
     is in depth order -- and each job writes its splats there. */
  if (total > csk) {
    uint64_t *a = realloc(sk_a, sizeof *a * total), *b = realloc(sk_b, sizeof *b * total);
    if (a) sk_a = a;
    if (b) sk_b = b;
    if (!a || !b) return;
    csk = total;
  }
  if (!grow((void **)&gat, &cgat, nspj, sizeof *gat)) return;
  par_for(nspj, gather_count, NULL);
  int n = 0;
  for (int j = 0; j < nspj; j++) { int m = gat[j]; gat[j] = n; n += m; }
  par_for(nspj, gather_keys, NULL);
  uint64_t *order = sort_keys(sk_a, sk_b, n);
  if (!order) return;
  if (order != sk_a) { sk_b = sk_a; sk_a = order; }           /* (three passes: it ends in the other) */
  nsk = n; nsplat_vis = n;
  int nj = (n + SCHUNK - 1) / SCHUNK;
  size_t nt = (size_t)stw * sth;
  if (nt + 1 > ctile) { int *q = realloc(tile_start, sizeof *q * (nt + 1)); if (!q) return; tile_start = q; ctile = nt + 1; }
  if ((size_t)nj * nt > cjob_cnt) { int *q = realloc(job_cnt, sizeof *q * (size_t)nj * nt); if (!q) return; job_cnt = q; cjob_cnt = (size_t)nj * nt; }
  par_for(nj, splat_count, NULL);
  size_t ent = 0;
  for (size_t t = 0; t < nt; t++) {
    tile_start[t] = (int)ent;
    for (int j = 0; j < nj; j++) { int *q = &job_cnt[(size_t)j * nt + t]; int c = *q; *q = (int)ent; ent += (size_t)c; }
  }
  tile_start[nt] = (int)ent;
  if (ent > (size_t)0x7fffffff) return;
  if (ent > ctlist) { uint64_t *q = realloc(tile_list, sizeof *q * (ent ? ent : 1)); if (!q) return; tile_list = q; ctlist = ent; }
  par_for(nj, splat_fill, NULL);
  nsplat_ent = ent;
  par_for((int)nt, splat_tile, NULL);
  sp_on = 1;
}

static void render(uint32_t *fb, int W, int H, int x, int y, int w, int h) {
  if (w <= 0 || h <= 0) { x = 0; y = 0; w = W; h = H; }
  if (x < 0) { w += x; x = 0; }
  if (y < 0) { h += y; y = 0; }
  if (x + w > W) w = W - x;
  if (y + h > H) h = H - y;
  if (w <= 0 || h <= 0) return;
  double t0 = now_ms();
  size_t np = (size_t)w * h;
  if (np > gcap) {
    GPix *g = realloc(gbuf, sizeof *g * np); float *f = realloc(hdr, sizeof *f * 3 * np);
    if (g) gbuf = g;
    if (f) hdr = f;
    if (!g || !f) return;
    gcap = np;
  }
  /* the camera */
  float cy = cosf(view.yaw), sy = sinf(view.yaw), cp = cosf(view.pitch), sp = sinf(view.pitch);
  cam.c = view.cam; cam.f = v3(sy * cp, sp, cy * cp); cam.r = v3(cy, 0, -sy); cam.u = vcross(cam.f, cam.r);
  cam.w = w; cam.h = h; cam.cx = (float)w * 0.5f; cam.cy = (float)h * 0.5f;
  cam.focal = (float)h * 0.5f / tanf(view.fov * (float)M_PI / 360.0f);
  /* the sun's box: around a point ahead of the camera, its centre snapped to the map's texels (no shimmer as it moves) */
  {
    const char *e = getenv("LINDEN_SHADOW"); if (e && atoi(e) >= 256 && atoi(e) <= 8192) SM = atoi(e);
    if (SM != st_sm) { free(smap); free(smap_st); smap = smap_st = NULL; st_ok = 0; }
    if (!smap) { smap = malloc(sizeof *smap * (size_t)SM * SM); smap_st = malloc(sizeof *smap_st * (size_t)SM * SM); st_sm = SM; }
    if (!smap_st) { free(smap); smap = NULL; }
    sh.l = view.sun_dir;
    V3 up = fabsf(sh.l.y) > 0.99f ? v3(1, 0, 0) : v3(0, 1, 0);
    sh.r = vnorm(vcross(up, sh.l)); sh.u = vcross(sh.l, sh.r);
    sh.half = 28.0f; sh.texel = 2 * sh.half / (float)SM;
    V3 focus = vadd(cam.c, vmul(cam.f, sh.half * 0.6f));
    /* (snapped to a grid of 1/16 of the box, not a texel: the kept map stays good while the camera walks about) */
    float step = sh.texel * (float)(SM / 16);
    float a = floorf(vdot(focus, sh.r) / step) * step, b = floorf(vdot(focus, sh.u) / step) * step, d = floorf(vdot(focus, sh.l) / step) * step;
    sh.c = vadd(vadd(vmul(sh.r, a), vmul(sh.u, b)), vmul(sh.l, d));
  }
  const char *nk = getenv("LINDEN_SHADOW_NOKEEP");          /* (the map drawn afresh every frame: a check of the kept one) */
  int nokeep = nk && nk[0] && nk[0] != '0';
  int rebuild = classify_draws() || nokeep;
  if (!dstat) return;
  if (nokeep) memset(dstat, 0, (size_t)ndraws);
  setup_tris(rebuild);
  double t1 = now_ms();
  if (smap) {
    int nb = (SM + BAND - 1) / BAND;
    if (rebuild) {                                  /* the kept map, drawn again, and copied whole */
      ShJob J = { smap_st, ctris, nctris, 1, smap, 0 };
      par_for(nb, shadow_band, &J);
      st_ok = 1; st_gen = mesh_gen; st_c = sh.c; st_l = sh.l; nst_draws = 0;
      for (int d = 0; d < ndraws; d++) if (dstat[d]) {
        if (nst_draws == cst_draws) { int c = cst_draws ? cst_draws * 2 : 64; Draw *p = realloc(st_draws, sizeof *p * (size_t)c); if (!p) { st_ok = 0; break; } st_draws = p; cst_draws = c; }
        st_draws[nst_draws++] = draws[d];
      }
    } else                                          /* what last frame's moving draws covered, put back */
      for (int y = dirty_y0; y <= dirty_y1; y++)
        memcpy(smap + (size_t)y * SM + dirty_x0, smap_st + (size_t)y * SM + dirty_x0, sizeof *smap * (size_t)(dirty_x1 - dirty_x0 + 1));
    dirty_x0 = dirty_y0 = SM; dirty_x1 = dirty_y1 = -1;
    for (int i = 0; i < nhtris; i++) {
      const STri *t = &htris[i];
      if (t->x0 < dirty_x0) dirty_x0 = t->x0;
      if (t->y0 < dirty_y0) dirty_y0 = t->y0;
      if (t->x1 > dirty_x1) dirty_x1 = t->x1;
      if (t->y1 > dirty_y1) dirty_y1 = t->y1;
    }
    if (nhtris) {                                   /* the moving draws, on top: only the bands they touch */
      ShJob J = { smap, htris, nhtris, 0, NULL, dirty_y0 / BAND };
      par_for(dirty_y1 / BAND - J.band0 + 1, shadow_band, &J);
    }
  }
  double t2 = now_ms();
  par_for(h, clear_row, NULL);
  par_for((h + BAND - 1) / BAND, raster_band, NULL);
  double t3 = now_ms();
  splats_render();                                  /* (first: a pixel they cover is not shaded) */
  double t3s = now_ms();
  par_for(h, shade_row, NULL);
  double t4 = now_ms();
  BW = (w + 3) / 4; BH = (h + 3) / 4;
  if ((size_t)BW * BH > bl_cap) {
    float *a = realloc(bl_a, sizeof *a * 3 * (size_t)BW * BH), *b = realloc(bl_b, sizeof *b * 3 * (size_t)BW * BH);
    if (a) bl_a = a;
    if (b) bl_b = b;
    if (!a || !b) BW = BH = 0; else bl_cap = (size_t)BW * BH;
  }
  if (view.bloom > 0 && BW > 0) {
    par_for(BH, bloom_down, NULL);
    for (int pass = 0; pass < 2; pass++) { par_for(BH, blur_h, NULL); par_for(BH, blur_v, NULL); }
  }
  tone_init();
  out_fb = fb; out_W = W; out_X = x; out_Y = y;
  par_for(h, tone_row, NULL);
  double t5 = now_ms();
  t_stage[0] = t1 - t0; t_stage[1] = t2 - t1; t_stage[2] = t3 - t2; t_stage[3] = t4 - t3s; t_stage[7] = t3s - t3; t_stage[4] = t5 - t4;
  t_stage[5] = (double)nstris; t_stage[6] = (double)(nhtris + nctris);
}

#include "linden3d_gl.c"

void r3d_stats(char *buf, int n) {
  if (gpu_drew) {
    snprintf(buf, (size_t)n, "gpu: upload %.1f  draw %.1f  read back %.1f ms  (%d tris, %d splats seen, %d jobs culled)",
             g_stage[0], g_stage[1], g_stage[2], (int)t_stage[5], nsplat_vis, nsplat_culled);
    return;
  }
  snprintf(buf, (size_t)n, "setup %.1f  shadow %.1f  raster %.1f  shade %.1f  splats %.1f  post %.1f ms  (%d tris, %d in the sun's map, %d splats seen, %d jobs culled, %zu tile entries)",
           t_stage[0], t_stage[1], t_stage[2], t_stage[3], t_stage[7], t_stage[4], (int)t_stage[5], (int)t_stage[6], nsplat_vis, nsplat_culled, nsplat_ent);
}

void r3d_cmd(int64_t op, const int64_t *p, uint32_t *fb, int W, int H) {
  view_init();
  float m[12];
  switch (op) {
  case 16: if (!gpu_render(fb, W, H, (int)p[0], (int)p[1], (int)p[2], (int)p[3])) render(fb, W, H, (int)p[0], (int)p[1], (int)p[2], (int)p[3]);
           ndraws = 0; nlights = 0; nsdraws = 0; break;
  case 17: view.cam = v3(fbits(p[0]), fbits(p[1]), fbits(p[2])); view.yaw = fbits(p[3]); view.pitch = fbits(p[4]); view.fov = fbits(p[5]);
           if (!(view.fov > 1 && view.fov < 179)) view.fov = 60;
           break;
  case 18: view.sun_dir = vnorm(v3(fbits(p[0]), fbits(p[1]), fbits(p[2]))); view.sun_col = v3(fbits(p[3]), fbits(p[4]), fbits(p[5])); break;
  case 19: view.zenith = v3(fbits(p[0]), fbits(p[1]), fbits(p[2])); view.horizon = v3(fbits(p[3]), fbits(p[4]), fbits(p[5])); view.ground = v3(fbits(p[6]), fbits(p[7]), fbits(p[8])); break;
  case 20: view.fog = fbits(p[0]); view.fog_col = v3(fbits(p[1]), fbits(p[2]), fbits(p[3])); break;
  case 21: if (grow((void **)&lights, &clights, nlights + 1, sizeof *lights)) { PLight *L = &lights[nlights++]; L->p = v3(fbits(p[0]), fbits(p[1]), fbits(p[2])); L->c = v3(fbits(p[3]), fbits(p[4]), fbits(p[5])); L->r = fbits(p[6]); if (!(L->r > 0)) nlights--; } break;
  case 22: rot_ypr(fbits(p[5]), fbits(p[6]), fbits(p[7]), fbits(p[8]), m, v3(fbits(p[2]), fbits(p[3]), fbits(p[4]))); add_draw((int)p[0], (int)p[1], m); break;
  case 23: view.exposure = fbits(p[0]); view.bloom = fbits(p[1]); break;
  case 25: if (grow((void **)&sdraws, &csdraws, nsdraws + 1, sizeof *sdraws)) sdraws[nsdraws++] = (int)p[0]; break;
  case 24: for (int i = 0; i < 12; i++) m[i] = fbits(p[2 + i]);
           add_draw((int)p[0], (int)p[1], m); break;
  }
}
