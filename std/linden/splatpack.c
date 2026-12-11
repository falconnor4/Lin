/* splatpack: a scene of 3D Gaussians (the .ply that 3D Gaussian Splatting and the tools after it write) into a
   Linden splat pack (.lsp) -- the form the engine loads, with everything that can be worked out ahead worked out:

     the splats       moved into the game's frame (metres, y up), the nearly invisible dropped, put in chunks of
                      nearby splats (for culling), and packed: 17 bytes a splat, 26 with the view-dependent colour
     the light        a grid of light probes (spherical harmonics, as l3.bake's), baked from the splats themselves:
                      what a mesh standing there would be lit by
     the collision    a grid of solid cells worked out from the splats -- the fallback when no one made a collision
                      mesh -- and the triangles of a collision mesh (an .obj, in the game's frame) when one is given

     splatpack in.ply out.lsp [options]
       --up x,y,z        the scene's up, in its own frame (default: worked out from the splats; give it if wrong)
       --scale s         metres a unit of the scene (default 1)
       --yaw deg         a turn about the up, after it is made y (then z is turned over: the engine is left-handed)
       --origin x,y,z    the scene's point that becomes the game's 0, in the scene's frame (default its middle)
       --min-opacity a   splats less opaque are dropped (default 0.01)
       --sh n            0: one colour a splat; 1: and how it changes with the view (default 1)
       --region x0,y0,z0,x1,y1,z1   the box (game frame) the light and the collision cover (default: the scene's core)
       --crop x0,y0,z0,x1,y1,z1     only the splats whose centres are in this box (game frame) are kept: an object cut
                         out of a capture of its surroundings (default: all of them)
       --cell m          the collision cell (default 0.125)
       --probe m         the probes' spacing (default 1)
       --collision f.obj a collision mesh (made by an artist; game frame)
       --min-clump n     solid clumps of fewer cells are a capture's floaters, and cleared (default 512)

   The scene's own light comes with it: the splats' colours are what the camera saw, so the pack keeps them as they
   are, and the engine draws them as they were seen.  Only what moves is lit -- by the probes.  (The format: below,
   at write_pack; the loader is linden3d.c's linden_splatpack.) */
#define _GNU_SOURCE
#include <math.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef struct { float x, y, z; } V3;
static V3 v3(float x, float y, float z) { V3 r = { x, y, z }; return r; }
static V3 vsub(V3 a, V3 b) { return v3(a.x - b.x, a.y - b.y, a.z - b.z); }
static V3 vmul(V3 a, float s) { return v3(a.x * s, a.y * s, a.z * s); }
static float vdot(V3 a, V3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
static V3 vcross(V3 a, V3 b) { return v3(a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x); }
static V3 vnorm(V3 a) { float l = sqrtf(vdot(a, a)); return l > 1e-20f ? vmul(a, 1 / l) : v3(0, 1, 0); }
static float clampf(float x, float a, float b) { return x < a ? a : x > b ? b : x; }
static void die(const char *m) { fprintf(stderr, "splatpack: %s\n", m); exit(1); }

/* a splat, in the game's frame */
typedef struct { V3 p; float s[3]; float q[4]; float rgb[3]; float op; float w[9]; float rad[3]; } Sp;   /* w: a vector a channel; rad: rgb as light */
static Sp *sp; static size_t nsp;

/* ---------------- reading the .ply ---------------- */
static float *read_ply(const char *path, size_t *n_out, int *np_out, int ix[64]) {
  FILE *f = fopen(path, "rb"); if (!f) die("cannot open the .ply");
  char line[512]; size_t n = 0; int np = 0;
  static const char *want[] = { "x", "y", "z", "f_dc_0", "f_dc_1", "f_dc_2", "opacity", "scale_0", "scale_1", "scale_2",
                                "rot_0", "rot_1", "rot_2", "rot_3" };
  for (int k = 0; k < 64; k++) ix[k] = -1;
  int in_vertex = 0;
  if (!fgets(line, sizeof line, f) || strncmp(line, "ply", 3)) die("not a .ply");
  while (fgets(line, sizeof line, f)) {
    if (!strncmp(line, "format", 6) && !strstr(line, "binary_little_endian")) die("only binary little-endian .ply files");
    if (!strncmp(line, "element", 7)) { char nm[64]; unsigned long long c; in_vertex = sscanf(line, "element %63s %llu", nm, &c) == 2 && !strcmp(nm, "vertex"); if (in_vertex) n = (size_t)c; else if (n) break; }
    else if (!strncmp(line, "property", 8) && in_vertex) {
      char ty[32], nm[64];
      if (sscanf(line, "property %31s %63s", ty, nm) != 2 || strcmp(ty, "float")) die("only float properties");
      for (int k = 0; k < 14; k++) if (!strcmp(nm, want[k])) ix[k] = np;
      if (!strncmp(nm, "f_rest_", 7)) { int r = atoi(nm + 7); if (r >= 0 && r < 45) ix[14 + r] = np; }
      np++;
    } else if (!strncmp(line, "end_header", 10)) break;
  }
  for (int k = 0; k < 14; k++) if (ix[k] < 0) { fprintf(stderr, "splatpack: the .ply has no '%s'\n", want[k]); exit(1); }
  if (!n) die("no splats");
  float *a = malloc(sizeof *a * n * (size_t)np); if (!a) die("out of memory");
  if (fread(a, sizeof *a * (size_t)np, n, f) != n) die("the .ply is shorter than its header says");
  fclose(f);
  *n_out = n; *np_out = np;
  return a;
}

/* ---------------- the frame: the scene's up made y, then turned, scaled and moved ---------------- */
static float M[3][3];                       /* rows: the game's x, y, z axes in the scene's frame (times nothing) */
static void qmul(const float a[4], const float b[4], float o[4]) {            /* w x y z */
  o[0] = a[0] * b[0] - a[1] * b[1] - a[2] * b[2] - a[3] * b[3];
  o[1] = a[0] * b[1] + a[1] * b[0] + a[2] * b[3] - a[3] * b[2];
  o[2] = a[0] * b[2] - a[1] * b[3] + a[2] * b[0] + a[3] * b[1];
  o[3] = a[0] * b[3] + a[1] * b[2] - a[2] * b[1] + a[3] * b[0];
}
static void mat_quat(float m[3][3], float q[4]) {                             /* a rotation matrix's quaternion */
  float t = m[0][0] + m[1][1] + m[2][2];
  if (t > 0) { float s = sqrtf(t + 1) * 2; q[0] = s / 4; q[1] = (m[2][1] - m[1][2]) / s; q[2] = (m[0][2] - m[2][0]) / s; q[3] = (m[1][0] - m[0][1]) / s; }
  else if (m[0][0] > m[1][1] && m[0][0] > m[2][2]) { float s = sqrtf(1 + m[0][0] - m[1][1] - m[2][2]) * 2; q[0] = (m[2][1] - m[1][2]) / s; q[1] = s / 4; q[2] = (m[0][1] + m[1][0]) / s; q[3] = (m[0][2] + m[2][0]) / s; }
  else if (m[1][1] > m[2][2]) { float s = sqrtf(1 + m[1][1] - m[0][0] - m[2][2]) * 2; q[0] = (m[0][2] - m[2][0]) / s; q[1] = (m[0][1] + m[1][0]) / s; q[2] = s / 4; q[3] = (m[1][2] + m[2][1]) / s; }
  else { float s = sqrtf(1 + m[2][2] - m[0][0] - m[1][1]) * 2; q[0] = (m[1][0] - m[0][1]) / s; q[1] = (m[0][2] + m[2][0]) / s; q[2] = (m[1][2] + m[2][1]) / s; q[3] = s / 4; }
}
static V3 rot(V3 a) { return v3(M[0][0] * a.x + M[0][1] * a.y + M[0][2] * a.z, M[1][0] * a.x + M[1][1] * a.y + M[1][2] * a.z, M[2][0] * a.x + M[2][1] * a.y + M[2][2] * a.z); }

/* the scene's up, when not given: the axis the dense middle of the scene is thinnest along (the ground is the most
   of a capture), pointing away from where most of it is -- the side the camera was on, which is above it */
static V3 guess_up(const float *a, size_t n, int np, const int *ix, V3 mid) {
  double C[3][3] = {{0}}; size_t m = 0;
  for (size_t i = 0; i < n; i += 7) {
    const float *r = a + i * (size_t)np;
    if (1 / (1 + expf(-r[ix[6]])) < 0.5f) continue;
    V3 d = vsub(v3(r[ix[0]], r[ix[1]], r[ix[2]]), mid);
    if (vdot(d, d) > 100) continue;
    float v[3] = { d.x, d.y, d.z };
    for (int p = 0; p < 3; p++) for (int q = 0; q < 3; q++) C[p][q] += v[p] * v[q];
    m++;
  }
  if (!m) return v3(0, 1, 0);
  V3 best = v3(0, 1, 0); double bl = 1e30;                 /* (the smallest of the covariance: tried over a sphere) */
  for (int k = 0; k < 20000; k++) {
    float z = 1 - 2 * (k + 0.5f) / 20000, r = sqrtf(1 - z * z), ph = k * 2.39996323f;
    V3 d = v3(r * cosf(ph), z, r * sinf(ph)); float v[3] = { d.x, d.y, d.z };
    double l = 0; for (int p = 0; p < 3; p++) for (int q = 0; q < 3; q++) l += v[p] * C[p][q] * v[q];
    if (l < bl) { bl = l; best = d; }
  }
  /* which way: more of the scene below the middle than above (the ground, and what stands on it, is below the
     camera that saw it all) -- by the median's side of the mean */
  size_t below = 0, tot = 0;
  for (size_t i = 0; i < n; i += 7) {
    const float *r = a + i * (size_t)np;
    V3 d = vsub(v3(r[ix[0]], r[ix[1]], r[ix[2]]), mid); if (vdot(d, d) > 100) continue;
    below += vdot(d, best) < 0; tot++;
  }
  return 2 * below < tot ? vmul(best, -1) : best;
}

/* ---------------- the colour, as the camera saw it ---------------- */
#define SH_C0 0.28209479f
/* the light the engine's tone curve (ACES, then sRGB, at exposure 1) shows as display colour c: the probes are baked
   in light, as the engine lights meshes, so a mesh lit by them looks as the splats around it do (the loader undoes
   the curve for the splats the same way: splatpack_load.h) */
static float untone(float c) {
  float y = c <= 0.04045f ? c / 12.92f : powf((c + 0.055f) / 1.055f, 2.4f);
  if (y > 0.95f) y = 0.95f;
  float A = 2.43f * y - 2.51f, B = 0.59f * y - 0.03f, C = 0.14f * y, disc = B * B - 4 * A * C;
  if (disc < 0) disc = 0;
  float x = (-B - sqrtf(disc)) / (2 * A); return x > 0 ? x : 0;
}
#define SH_C1 0.48860251f

/* ---------------- the chunks: the splats in Morton order of their centres, cut into runs ---------------- */
#define CHUNK 4096
static uint64_t spread3(uint32_t v) {
  uint64_t x = v & 0x1fffff;
  x = (x | x << 32) & 0x1f00000000ffffULL; x = (x | x << 16) & 0x1f0000ff0000ffULL;
  x = (x | x << 8) & 0x100f00f00f00f00fULL; x = (x | x << 4) & 0x10c30c30c30c30c3ULL; x = (x | x << 2) & 0x1249249249249249ULL;
  return x;
}
typedef struct { uint64_t key; uint32_t i; } Key;
static int key_cmp(const void *a, const void *b) { const Key *x = a, *y = b; return x->key < y->key ? -1 : x->key > y->key ? 1 : (x->i > y->i) - (x->i < y->i); }

/* ---------------- the grid the light and the collision come from ---------------- */
static V3 g_lo; static float g_cell; static int gx, gy, gz;
static float *g_tr;      /* what each cell lets through (1: empty) */
static float *g_col;     /* the colour it shows, weighted (rgb) and the weight (a) */
static size_t gidx(int x, int y, int z) { return ((size_t)z * gy + y) * gx + x; }

/* the far scene, as seen from the middle: a map of the directions (latitude, longitude), for the rays that leave */
#define EH 32
#define EW 64
static float env[EH][EW][3]; static V3 g_mid;
static void env_bin(V3 d, int *i, int *j) {
  float th = acosf(clampf(d.y, -1, 1)), ph = atan2f(d.z, d.x); if (ph < 0) ph += 2 * (float)M_PI;
  *i = (int)(th / (float)M_PI * EH); if (*i >= EH) *i = EH - 1;
  *j = (int)(ph / (2 * (float)M_PI) * EW); if (*j >= EW) *j = EW - 1;
}

static void cov_of(const Sp *s, float C[6]) {
  float qw = s->q[0], qx = s->q[1], qy = s->q[2], qz = s->q[3];
  float R[3][3] = {
    { 1 - 2 * (qy * qy + qz * qz), 2 * (qx * qy - qw * qz), 2 * (qx * qz + qw * qy) },
    { 2 * (qx * qy + qw * qz), 1 - 2 * (qx * qx + qz * qz), 2 * (qy * qz - qw * qx) },
    { 2 * (qx * qz - qw * qy), 2 * (qy * qz + qw * qx), 1 - 2 * (qx * qx + qy * qy) } };
  float s2[3] = { s->s[0] * s->s[0], s->s[1] * s->s[1], s->s[2] * s->s[2] };
  float K[3][3];
  for (int r = 0; r < 3; r++) for (int k = 0; k < 3; k++) K[r][k] = R[r][0] * s2[0] * R[k][0] + R[r][1] * s2[1] * R[k][1] + R[r][2] * s2[2] * R[k][2];
  C[0] = K[0][0]; C[1] = K[0][1]; C[2] = K[0][2]; C[3] = K[1][1]; C[4] = K[1][2]; C[5] = K[2][2];
}

/* each splat into the cells around it: how much of each it covers (its density at the cell's middle) and the colour
   it shows there.  A splat wider than BIG is the far scene (sky, hills), not a thing in it: it goes to the map */
#define BIG 1.5f
static void grid_fill(void) {
  size_t nc = (size_t)gx * gy * gz;
  g_tr = malloc(sizeof *g_tr * nc); g_col = calloc(nc * 4, sizeof *g_col);
  if (!g_tr || !g_col) die("out of memory (the grid)");
  for (size_t i = 0; i < nc; i++) g_tr[i] = 1;
  static float ew[EH][EW];
  for (size_t i = 0; i < nsp; i++) {
    const Sp *s = &sp[i];
    float big = fmaxf(s->s[0], fmaxf(s->s[1], s->s[2]));
    V3 q = vsub(s->p, g_lo);
    int out = q.x < 0 || q.y < 0 || q.z < 0 || q.x >= gx * g_cell || q.y >= gy * g_cell || q.z >= gz * g_cell;
    if (out || big > BIG) {                                      /* the far scene */
      int a, b; env_bin(vnorm(vsub(s->p, g_mid)), &a, &b);
      float w = s->op * fminf(big * big, 100.0f);
      for (int c = 0; c < 3; c++) env[a][b][c] += w * s->rad[c];
      ew[a][b] += w;
      if (out) continue;
      if (big > BIG) continue;
    }
    float C[6]; cov_of(s, C);
    /* the inverse of the covariance, widened by the cell (a box filter: a quarter cell's square on each axis) -- so
       a splat far thinner than a cell, the ground's flat discs, still fills the cells it passes through */
    float wc = 0.25f * g_cell * g_cell;
    float a = C[0] + wc, b = C[1], c = C[2], d = C[3] + wc, e = C[4], f = C[5] + wc;
    float A = d * f - e * e, B = c * e - b * f, Cc = b * e - c * d, det = a * A + b * B + c * Cc;
    if (!(det > 0)) continue;
    float D = (a * f - c * c), E = (b * c - a * e), F = (a * d - b * b), id = 1 / det;
    float I[6] = { A * id, B * id, Cc * id, D * id, E * id, F * id };
    /* its reach: three deviations, at least the cell's half (a splat smaller than a cell still marks the one it is in) */
    float rx = 3 * sqrtf(a), ry = 3 * sqrtf(d), rz = 3 * sqrtf(f);
    int x0 = (int)floorf((q.x - rx) / g_cell), x1 = (int)floorf((q.x + rx) / g_cell);
    int y0 = (int)floorf((q.y - ry) / g_cell), y1 = (int)floorf((q.y + ry) / g_cell);
    int z0 = (int)floorf((q.z - rz) / g_cell), z1 = (int)floorf((q.z + rz) / g_cell);
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (z0 < 0) z0 = 0;
    if (x1 >= gx) x1 = gx - 1;
    if (y1 >= gy) y1 = gy - 1;
    if (z1 >= gz) z1 = gz - 1;
    for (int z = z0; z <= z1; z++) for (int y = y0; y <= y1; y++) for (int x = x0; x <= x1; x++) {
      V3 r = vsub(v3(g_lo.x + (x + 0.5f) * g_cell, g_lo.y + (y + 0.5f) * g_cell, g_lo.z + (z + 0.5f) * g_cell), s->p);
      float m = I[0] * r.x * r.x + I[3] * r.y * r.y + I[5] * r.z * r.z + 2 * (I[1] * r.x * r.y + I[2] * r.x * r.z + I[4] * r.y * r.z);
      if (m > 9) continue;
      float al = s->op * expf(-0.5f * m);
      if (al < 1.0f / 255) continue;
      size_t k = gidx(x, y, z);
      g_tr[k] *= 1 - fminf(al, 0.999f);
      for (int ch = 0; ch < 3; ch++) g_col[k * 4 + ch] += al * s->rad[ch];
      g_col[k * 4 + 3] += al;
    }
  }
  /* the map's empty directions: the mean of their neighbours, over and over */
  float mean[3] = { 0 }, mw = 0;
  for (int i = 0; i < EH; i++) for (int j = 0; j < EW; j++) { for (int c = 0; c < 3; c++) mean[c] += env[i][j][c]; mw += ew[i][j]; }
  for (int i = 0; i < EH; i++) for (int j = 0; j < EW; j++) {
    if (ew[i][j] > 0) for (int c = 0; c < 3; c++) env[i][j][c] /= ew[i][j];
    else for (int c = 0; c < 3; c++) env[i][j][c] = -1;
  }
  for (int pass = 0; pass < 64; pass++) {
    int left = 0;
    for (int i = 0; i < EH; i++) for (int j = 0; j < EW; j++) {
      if (env[i][j][0] >= 0) continue;
      float acc[3] = { 0 }; int k = 0;
      for (int di = -1; di <= 1; di++) for (int dj = -1; dj <= 1; dj++) {
        int a = i + di, b = (j + dj + EW) % EW; if (a < 0 || a >= EH) continue;
        if (env[a][b][0] < 0) continue;
        for (int c = 0; c < 3; c++) acc[c] += env[a][b][c];
        k++;
      }
      if (k) for (int c = 0; c < 3; c++) env[i][j][c] = -2 - acc[c] / k;      /* (marked: filled this pass) */
      else left++;
    }
    for (int i = 0; i < EH; i++) for (int j = 0; j < EW; j++) if (env[i][j][0] <= -2) for (int c = 0; c < 3; c++) env[i][j][c] = -2 - env[i][j][c];
    if (!left) break;
  }
  for (int i = 0; i < EH; i++) for (int j = 0; j < EW; j++) if (env[i][j][0] < 0) for (int c = 0; c < 3; c++) env[i][j][c] = mw > 0 ? mean[c] / mw : 0.5f;
}

/* THE COLLISION GRID: a cell is solid when the splats in it hide most of what is behind it.  Then what is solid
   alone -- a floater, a speck of noise in the air -- is cleared: a solid cell needs solid neighbours. */
static uint8_t *solid; static int min_clump = 512;
static void grid_solid(void) {
  size_t nc = (size_t)gx * gy * gz;
  uint8_t *a = calloc(nc, 1); solid = calloc((nc + 7) / 8, 1);
  if (!a || !solid) die("out of memory (the collision)");
  for (size_t i = 0; i < nc; i++) a[i] = g_tr[i] < 0.4f;
  size_t kept = 0;
  for (int z = 0; z < gz; z++) for (int y = 0; y < gy; y++) for (int x = 0; x < gx; x++) {
    size_t k = gidx(x, y, z); if (!a[k]) continue;
    int nb = 0;
    for (int dz = -1; dz <= 1; dz++) for (int dy = -1; dy <= 1; dy++) for (int dx = -1; dx <= 1; dx++) {
      int X = x + dx, Y = y + dy, Z = z + dz;
      if ((dx || dy || dz) && X >= 0 && Y >= 0 && Z >= 0 && X < gx && Y < gy && Z < gz) nb += a[gidx(X, Y, Z)];
    }
    if (nb >= 4) { solid[k >> 3] |= (uint8_t)(1 << (k & 7)); kept++; }
  }
  /* and what is solid but small -- a clump of cells touching nothing else solid, as a capture's floaters are -- is
     cleared too: the ground, a train, a post are each one large piece (min_clump cells, at the least) */
  size_t dropped = 0, clumps = 0;
  if (min_clump > 1) {
    uint32_t *stack = malloc(sizeof *stack * nc), *part = malloc(sizeof *part * nc);
    uint8_t *seen = calloc(nc, 1);
    if (!stack || !part || !seen) die("out of memory (the clumps)");
    for (size_t k0 = 0; k0 < nc; k0++) {
      if (seen[k0] || !(solid[k0 >> 3] >> (k0 & 7) & 1)) continue;
      size_t ns = 0, np = 0; stack[ns++] = (uint32_t)k0; seen[k0] = 1;
      while (ns) {
        size_t k = stack[--ns]; part[np++] = (uint32_t)k;
        int x = (int)(k % (size_t)gx), y = (int)(k / (size_t)gx % (size_t)gy), z = (int)(k / ((size_t)gx * gy));
        static const int d6[6][3] = { { 1, 0, 0 }, { -1, 0, 0 }, { 0, 1, 0 }, { 0, -1, 0 }, { 0, 0, 1 }, { 0, 0, -1 } };
        for (int q = 0; q < 6; q++) {
          int X = x + d6[q][0], Y = y + d6[q][1], Z = z + d6[q][2];
          if (X < 0 || Y < 0 || Z < 0 || X >= gx || Y >= gy || Z >= gz) continue;
          size_t m = gidx(X, Y, Z);
          if (!seen[m] && (solid[m >> 3] >> (m & 7) & 1)) { seen[m] = 1; stack[ns++] = (uint32_t)m; }
        }
      }
      clumps++;
      if (np < (size_t)min_clump) { for (size_t i = 0; i < np; i++) solid[part[i] >> 3] &= (uint8_t)~(1 << (part[i] & 7)); dropped += np; }
    }
    free(stack); free(part); free(seen);
  }
  fprintf(stderr, "splatpack: collision: %dx%dx%d cells of %.3f m, %zu solid (%zu in clumps under %d cells cleared, of %zu clumps)\n",
          gx, gy, gz, g_cell, kept - dropped, dropped, min_clump, clumps);
  free(a);
}

/* THE PROBES: from each, rays to every side, through the grid -- each cell dims what is behind it and adds its
   colour -- and out to the far scene; what they bring back, projected on the spherical harmonics as l3.bake's are
   (the polynomials without their constants, times 4 pi over the rays).  A probe whose rays mostly meet something
   at once is inside a thing, and not to be trusted (its validity, as l3.bake's). */
static V3 p_lo; static float p_sp; static int px, py, pz; static float *probes;
#define PRAYS 256
static void sh9(V3 n, float b[9]) { b[0] = 1; b[1] = n.y; b[2] = n.z; b[3] = n.x; b[4] = n.x * n.y; b[5] = n.y * n.z; b[6] = 3 * n.z * n.z - 1; b[7] = n.x * n.z; b[8] = n.x * n.x - n.y * n.y; }
static void bake_probe(int pi) {
  int x = pi % px, y = pi / px % py, z = pi / (px * py);
  V3 o = v3(p_lo.x + x * p_sp, p_lo.y + y * p_sp, p_lo.z + z * p_sp);
  float *out = probes + (size_t)pi * 28; memset(out, 0, sizeof *out * 28);
  int near = 0; float step = g_cell * 0.5f;
  for (int r = 0; r < PRAYS; r++) {
    float dz = 1 - 2 * (r + 0.5f) / PRAYS, rr = sqrtf(fmaxf(0, 1 - dz * dz)), ph = (float)r * 2.39996323f;
    V3 d = v3(rr * cosf(ph), dz, rr * sinf(ph));
    float T = 1, L[3] = { 0, 0, 0 }, t = 0, hit_t = -1;
    float tmax = (gx + gy + gz) * g_cell;
    while (t < tmax && T > 0.01f) {
      V3 q = vsub(v3(o.x + d.x * t, o.y + d.y * t, o.z + d.z * t), g_lo);
      int cx = (int)floorf(q.x / g_cell), cy = (int)floorf(q.y / g_cell), cz = (int)floorf(q.z / g_cell);
      if (cx < 0 || cy < 0 || cz < 0 || cx >= gx || cy >= gy || cz >= gz) break;
      size_t k = gidx(cx, cy, cz);
      float tr = g_tr[k];
      if (tr < 0.999f) {
        float a = 1 - powf(tr, step / g_cell), w = g_col[k * 4 + 3];
        if (w > 0) for (int c = 0; c < 3; c++) L[c] += T * a * g_col[k * 4 + c] / w;
        T *= 1 - a;
        if (hit_t < 0 && T < 0.5f) hit_t = t;
      }
      t += step;
    }
    if (T > 0.01f) { int a, b; env_bin(d, &a, &b); for (int c = 0; c < 3; c++) L[c] += T * env[a][b][c]; }
    if (hit_t >= 0 && hit_t < 0.3f) near++;
    float b[9]; sh9(d, b);
    for (int c = 0; c < 3; c++) for (int k = 0; k < 9; k++) out[c * 9 + k] += L[c] * b[k] * (4 * (float)M_PI / PRAYS);
  }
  float fr = (float)near / PRAYS;
  out[27] = fr < 0.1f ? 1 : fmaxf(0, 1 - 5 * (fr - 0.1f));
}
static int next_probe; static pthread_mutex_t pm = PTHREAD_MUTEX_INITIALIZER;
static void *bake_worker(void *v) {
  (void)v;
  for (;;) { pthread_mutex_lock(&pm); int i = next_probe++; pthread_mutex_unlock(&pm); if (i >= px * py * pz) return NULL; bake_probe(i); }
}

/* ---------------- a collision mesh (.obj: v and f lines; faces fanned into triangles) ---------------- */
static float *tris; static size_t ntri;
static void read_obj(const char *path) {
  FILE *f = fopen(path, "r"); if (!f) die("cannot open the collision mesh");
  float *v = NULL; size_t nv = 0, cv = 0, ct = 0; char line[1024];
  while (fgets(line, sizeof line, f)) {
    if (line[0] == 'v' && line[1] == ' ') {
      if (nv == cv) { cv = cv ? cv * 2 : 1024; v = realloc(v, sizeof *v * 3 * cv); if (!v) die("out of memory"); }
      if (sscanf(line + 2, "%f %f %f", &v[nv * 3], &v[nv * 3 + 1], &v[nv * 3 + 2]) == 3) nv++;
    } else if (line[0] == 'f' && line[1] == ' ') {
      long ix[64]; int k = 0; char *p = line + 2;
      while (*p && k < 64) {
        while (*p == ' ' || *p == '\t') p++;
        if (!*p || *p == '\n' || *p == '\r') break;
        long i = strtol(p, &p, 10); while (*p && *p != ' ' && *p != '\t' && *p != '\n') p++;
        ix[k++] = i < 0 ? (long)nv + i : i - 1;
      }
      for (int j = 1; j + 1 < k; j++) {
        long t[3] = { ix[0], ix[j], ix[j + 1] };
        if (t[0] < 0 || t[1] < 0 || t[2] < 0 || t[0] >= (long)nv || t[1] >= (long)nv || t[2] >= (long)nv) die("a face names a vertex the mesh does not have");
        if (ntri == ct) { ct = ct ? ct * 2 : 1024; tris = realloc(tris, sizeof *tris * 9 * ct); if (!tris) die("out of memory"); }
        for (int c = 0; c < 3; c++) memcpy(&tris[ntri * 9 + c * 3], &v[t[c] * 3], sizeof *v * 3);
        ntri++;
      }
    }
  }
  fclose(f); free(v);
  fprintf(stderr, "splatpack: collision mesh: %zu triangles\n", ntri);
}

/* ---------------- the pack ----------------
   (all little-endian)
     "LSP1"  u32 version (1)
     u32 n  u32 chunks  u32 sh (0 or 1)  f32 log-scale min, max  f32 view term's largest
     chunks:  u32 first, count  f32 lo[3] hi[3]  (the centres' box)  f32 reach (the widest's three deviations)
     splats, chunk by chunk:
       u16 x y z (in the chunk's box)  u8 scale x y z (log, between the min and max)  u8 rotation w x y z (x127.5)
       u8 r g b (as seen)  u8 opacity  [sh 1: i8 9 -- the view term, a vector a channel, over its largest]
     u32 probes?  then u32 nx ny nz  f32 origin[3] spacing  f32 28 a probe (27 coefficients, validity)
     u32 grid?    then u32 gx gy gz  f32 origin[3] cell  u8 bits (x fastest, then y, then z)
     u32 triangles  f32 9 each */
static int cmpf(const void *x, const void *y) { float u = *(const float *)x, v = *(const float *)y; return (u > v) - (u < v); }
static void w32(FILE *f, uint32_t v) { fwrite(&v, 4, 1, f); }
static void wf(FILE *f, float v) { fwrite(&v, 4, 1, f); }

int main(int argc, char **argv) {
  if (argc < 3) { fprintf(stderr, "usage: splatpack in.ply out.lsp [--up x,y,z] [--scale s] [--yaw deg] [--origin x,y,z] [--min-opacity a] [--sh 0|1] [--region x0,y0,z0,x1,y1,z1] [--crop x0,y0,z0,x1,y1,z1] [--cell m] [--probe m] [--collision f.obj]\n"); return 2; }
  const char *in = argv[1], *outp = argv[2], *obj = NULL;
  float scale = 1, yaw = 0, minop = 0.01f, cell = 0.125f, psp = 1; int shd = 1, have_up = 0, have_origin = 0, have_region = 0, have_crop = 0;
  V3 up = v3(0, 1, 0), origin = v3(0, 0, 0); float region[6], crop[6];
  for (int i = 3; i < argc; i++) {
    const char *a = argv[i], *v = i + 1 < argc ? argv[i + 1] : NULL;
    if (!v) die("an option without its value");
    if (!strcmp(a, "--up")) { if (sscanf(v, "%f,%f,%f", &up.x, &up.y, &up.z) != 3) die("--up x,y,z"); have_up = 1; }
    else if (!strcmp(a, "--scale")) scale = strtof(v, NULL);
    else if (!strcmp(a, "--yaw")) yaw = strtof(v, NULL);
    else if (!strcmp(a, "--origin")) { if (sscanf(v, "%f,%f,%f", &origin.x, &origin.y, &origin.z) != 3) die("--origin x,y,z"); have_origin = 1; }
    else if (!strcmp(a, "--min-opacity")) minop = strtof(v, NULL);
    else if (!strcmp(a, "--sh")) shd = atoi(v) ? 1 : 0;
    else if (!strcmp(a, "--region")) { if (sscanf(v, "%f,%f,%f,%f,%f,%f", &region[0], &region[1], &region[2], &region[3], &region[4], &region[5]) != 6) die("--region x0,y0,z0,x1,y1,z1"); have_region = 1; }
    else if (!strcmp(a, "--crop")) { if (sscanf(v, "%f,%f,%f,%f,%f,%f", &crop[0], &crop[1], &crop[2], &crop[3], &crop[4], &crop[5]) != 6) die("--crop x0,y0,z0,x1,y1,z1"); have_crop = 1; }
    else if (!strcmp(a, "--cell")) cell = strtof(v, NULL);
    else if (!strcmp(a, "--probe")) psp = strtof(v, NULL);
    else if (!strcmp(a, "--collision")) obj = v;
    else if (!strcmp(a, "--min-clump")) min_clump = atoi(v);
    else { fprintf(stderr, "splatpack: unknown option %s\n", a); return 2; }
    i++;
  }
  if (!(scale > 0) || !(cell > 0.01f) || !(psp > 0.05f)) die("a scale, cell or spacing that is not a size");
  size_t n; int np, ix[64];
  float *a = read_ply(in, &n, &np, ix);
  int nrest = 0; while (nrest < 45 && ix[14 + nrest] >= 0) nrest++;
  if (nrest < 9) shd = 0;
  int per = nrest / 3;                                     /* (the rest's coefficients a channel: 3, 8 or 15) */

  /* the middle: the median of the opaque splats' centres (by coordinate) */
  if (!have_origin) {
    size_t m = 0; float *c[3];
    for (int k = 0; k < 3; k++) c[k] = malloc(sizeof(float) * n);
    for (size_t i = 0; i < n; i++) { const float *r = a + i * (size_t)np; if (1 / (1 + expf(-r[ix[6]])) < 0.5f) continue; for (int k = 0; k < 3; k++) c[k][m] = r[ix[k]]; m++; }
    for (int k = 0; k < 3; k++) {
      float *v = c[k]; size_t lo = 0, hi = m ? m - 1 : 0, want = m / 2;          /* (a selection, not a sort) */
      while (lo < hi) {
        float pv = v[(lo + hi) / 2]; size_t i = lo, j = hi;
        while (i <= j) { while (v[i] < pv) i++; while (v[j] > pv) j--; if (i <= j) { float t = v[i]; v[i] = v[j]; v[j] = t; i++; if (j) j--; } }
        if (want <= j) hi = j; else if (want >= i) lo = i; else break;
      }
      (&origin.x)[k] = m ? v[want] : 0;
      free(c[k]);
    }
  }
  if (!have_up) {
    up = guess_up(a, n, np, ix, origin);
    fprintf(stderr, "splatpack: up worked out as %.3f,%.3f,%.3f (give --up if the scene comes out on its side)\n", up.x, up.y, up.z);
  }
  up = vnorm(up);
  /* the game's axes in the scene's frame: y the up; x and z any two square to it, then the yaw */
  V3 ax = fabsf(up.x) < 0.9f ? v3(1, 0, 0) : v3(0, 0, 1);
  V3 gzv = vnorm(vcross(ax, up)), gxv = vcross(up, gzv);
  float cy = cosf(yaw * (float)M_PI / 180), sy = sinf(yaw * (float)M_PI / 180);
  V3 rx = v3(cy * gxv.x - sy * gzv.x, cy * gxv.y - sy * gzv.y, cy * gxv.z - sy * gzv.z);
  V3 rz = v3(sy * gxv.x + cy * gzv.x, sy * gxv.y + cy * gzv.y, sy * gxv.z + cy * gzv.z);
  M[0][0] = rx.x; M[0][1] = rx.y; M[0][2] = rx.z; M[1][0] = up.x; M[1][1] = up.y; M[1][2] = up.z; M[2][0] = rz.x; M[2][1] = rz.y; M[2][2] = rz.z;
  float qm[4]; mat_quat(M, qm);

  /* the splats, into the game's frame */
  sp = malloc(sizeof *sp * n); if (!sp) die("out of memory");
  for (size_t i = 0; i < n; i++) {
    const float *r = a + i * (size_t)np;
    float op = 1 / (1 + expf(-r[ix[6]]));
    if (!(op >= minop)) continue;
    Sp *s = &sp[nsp];
    s->p = vmul(rot(vsub(v3(r[ix[0]], r[ix[1]], r[ix[2]]), origin)), scale);
    for (int k = 0; k < 3; k++) s->s[k] = expf(r[ix[7 + k]]) * scale;
    float q[4] = { r[ix[10]], r[ix[11]], r[ix[12]], r[ix[13]] }, ql = sqrtf(q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3]);
    if (!(ql > 1e-12f)) { q[0] = 1; q[1] = q[2] = q[3] = 0; ql = 1; }
    for (int k = 0; k < 4; k++) q[k] /= ql;
    qmul(qm, q, s->q);
    if (s->q[0] < 0) for (int k = 0; k < 4; k++) s->q[k] = -s->q[k];
    for (int c = 0; c < 3; c++) { s->rgb[c] = clampf(0.5f + SH_C0 * r[ix[3 + c]], 0, 1); s->rad[c] = untone(s->rgb[c]); }
    s->op = op;
    /* the view term (the first band): its colour is the dot of a vector with the direction the splat is seen from
       (the camera towards it), which turns as the directions do */
    for (int c = 0; c < 3; c++) {
      V3 w = v3(0, 0, 0);
      if (shd) { float c0 = r[ix[14 + c * per]], c1 = r[ix[14 + c * per + 1]], c2 = r[ix[14 + c * per + 2]]; w = rot(v3(-SH_C1 * c2, -SH_C1 * c0, SH_C1 * c1)); }
      s->w[c * 3] = w.x; s->w[c * 3 + 1] = w.y; s->w[c * 3 + 2] = w.z;
    }
    /* and the mirror: a capture's frame is right-handed, the engine's (x right, y up, z ahead) left-handed -- so z
       is turned over, and with it the rotations (a reflection's conjugate: x and y of the quaternion change sign)
       and the view term's vectors */
    s->p.z = -s->p.z; s->q[1] = -s->q[1]; s->q[2] = -s->q[2];
    for (int c = 0; c < 3; c++) s->w[c * 3 + 2] = -s->w[c * 3 + 2];
    if (have_crop && (s->p.x < crop[0] || s->p.y < crop[1] || s->p.z < crop[2] || s->p.x > crop[3] || s->p.y > crop[4] || s->p.z > crop[5])) continue;
    nsp++;
  }
  free(a);
  fprintf(stderr, "splatpack: %zu of %zu splats kept (opacity at least %.3f%s)\n", nsp, n, minop, have_crop ? ", in the crop's box" : "");
  if (!nsp) die("no splats left");

  /* the region: given, or the box of the middle 96% of the opaque splats, a metre more each side */
  if (!have_region) {
    size_t m = 0; float *c[3];
    for (int k = 0; k < 3; k++) c[k] = malloc(sizeof(float) * nsp);
    for (size_t i = 0; i < nsp; i++) if (sp[i].op >= 0.3f) { c[0][m] = sp[i].p.x; c[1][m] = sp[i].p.y; c[2][m] = sp[i].p.z; m++; }
    for (int k = 0; k < 3; k++) {
      qsort(c[k], m, sizeof(float), cmpf);
      region[k] = m ? c[k][m * 2 / 100] - 1 : -10; region[k + 3] = m ? c[k][m * 98 / 100] + 1 : 10;
      free(c[k]);
    }
  }
  fprintf(stderr, "splatpack: region %.1f,%.1f,%.1f .. %.1f,%.1f,%.1f\n", region[0], region[1], region[2], region[3], region[4], region[5]);

  /* the chunks */
  float lo[3] = { 1e30f, 1e30f, 1e30f }, hi[3] = { -1e30f, -1e30f, -1e30f };
  for (size_t i = 0; i < nsp; i++) for (int k = 0; k < 3; k++) { float v = (&sp[i].p.x)[k]; if (v < lo[k]) lo[k] = v; if (v > hi[k]) hi[k] = v; }
  Key *keys = malloc(sizeof *keys * nsp); if (!keys) die("out of memory");
  for (size_t i = 0; i < nsp; i++) {
    uint32_t q[3];
    for (int k = 0; k < 3; k++) {
      /* (the region's box spread over most of the bits, what is past it squeezed in: the far scene is coarser) */
      float v = (&sp[i].p.x)[k], r0 = region[k], r1 = region[k + 3], t;
      if (v < r0) t = 0.1f * (1 - (r0 - v) / (r0 - lo[k] + 1e-6f));
      else if (v > r1) t = 0.9f + 0.1f * ((v - r1) / (hi[k] - r1 + 1e-6f));
      else t = 0.1f + 0.8f * (v - r0) / (r1 - r0);
      q[k] = (uint32_t)(clampf(t, 0, 1) * 2097151.0f);
    }
    keys[i].key = spread3(q[0]) | spread3(q[1]) << 1 | spread3(q[2]) << 2; keys[i].i = (uint32_t)i;
  }
  qsort(keys, nsp, sizeof *keys, key_cmp);
  size_t nch = (nsp + CHUNK - 1) / CHUNK;
  float lsmin = 1e30f, lsmax = -1e30f, wmax = 1e-6f;
  for (size_t i = 0; i < nsp; i++) {
    for (int k = 0; k < 3; k++) { float l = logf(fmaxf(sp[i].s[k], 1e-7f)); if (l < lsmin) lsmin = l; if (l > lsmax) lsmax = l; }
    for (int k = 0; k < 9; k++) if (fabsf(sp[i].w[k]) > wmax) wmax = fabsf(sp[i].w[k]);
  }
  if (lsmax - lsmin < 1e-3f) lsmax = lsmin + 1e-3f;

  /* the grid, the collision, the probes */
  g_cell = cell; g_lo = v3(region[0], region[1], region[2]);
  for (;;) {
    gx = (int)ceilf((region[3] - region[0]) / g_cell); gy = (int)ceilf((region[4] - region[1]) / g_cell); gz = (int)ceilf((region[5] - region[2]) / g_cell);
    if ((double)gx * gy * gz <= 24e6) break;
    g_cell *= 1.25f;
  }
  if (g_cell != cell) fprintf(stderr, "splatpack: the region is large: cells of %.3f m\n", g_cell);
  g_mid = v3((region[0] + region[3]) / 2, (region[1] + region[4]) / 2, (region[2] + region[5]) / 2);
  grid_fill();
  grid_solid();
  if (obj) read_obj(obj);
  p_sp = psp; p_lo = g_lo;
  px = (int)floorf((region[3] - region[0]) / psp) + 1; py = (int)floorf((region[4] - region[1]) / psp) + 1; pz = (int)floorf((region[5] - region[2]) / psp) + 1;
  while ((double)px * py * pz > 500000) { p_sp *= 1.25f; px = (int)floorf((region[3] - region[0]) / p_sp) + 1; py = (int)floorf((region[4] - region[1]) / p_sp) + 1; pz = (int)floorf((region[5] - region[2]) / p_sp) + 1; }
  probes = malloc(sizeof *probes * 28 * (size_t)px * py * pz); if (!probes) die("out of memory");
  {
    long nt = sysconf(_SC_NPROCESSORS_ONLN); if (nt < 1) nt = 1;
    if (nt > 64) nt = 64;
    pthread_t th[64];
    for (long t = 0; t < nt; t++) pthread_create(&th[t], NULL, bake_worker, NULL);
    for (long t = 0; t < nt; t++) pthread_join(th[t], NULL);
  }
  fprintf(stderr, "splatpack: %dx%dx%d probes, %.2f m apart\n", px, py, pz, p_sp);

  /* the pack */
  FILE *f = fopen(outp, "wb"); if (!f) die("cannot write the pack");
  fwrite("LSP1", 1, 4, f); w32(f, 1);
  w32(f, (uint32_t)nsp); w32(f, (uint32_t)nch); w32(f, (uint32_t)shd); wf(f, lsmin); wf(f, lsmax); wf(f, wmax);
  float *cb = malloc(sizeof *cb * 7 * nch); if (!cb) die("out of memory");
  for (size_t c = 0; c < nch; c++) {
    size_t a0 = c * CHUNK, a1 = a0 + CHUNK < nsp ? a0 + CHUNK : nsp;
    float l[3] = { 1e30f, 1e30f, 1e30f }, h[3] = { -1e30f, -1e30f, -1e30f }, reach = 0;
    for (size_t i = a0; i < a1; i++) {
      const Sp *s = &sp[keys[i].i];
      for (int k = 0; k < 3; k++) { float v = (&s->p.x)[k]; if (v < l[k]) l[k] = v; if (v > h[k]) h[k] = v; }
      float r = 3 * fmaxf(s->s[0], fmaxf(s->s[1], s->s[2])); if (r > reach) reach = r;
    }
    w32(f, (uint32_t)a0); w32(f, (uint32_t)(a1 - a0));
    for (int k = 0; k < 3; k++) { wf(f, l[k]); cb[c * 7 + k] = l[k]; }
    for (int k = 0; k < 3; k++) { wf(f, h[k]); cb[c * 7 + 3 + k] = h[k]; }
    wf(f, reach); cb[c * 7 + 6] = reach;
  }
  for (size_t c = 0; c < nch; c++) {
    size_t a0 = c * CHUNK, a1 = a0 + CHUNK < nsp ? a0 + CHUNK : nsp;
    for (size_t i = a0; i < a1; i++) {
      const Sp *s = &sp[keys[i].i]; uint8_t rec[26]; int o = 0;
      for (int k = 0; k < 3; k++) {
        float ext = cb[c * 7 + 3 + k] - cb[c * 7 + k];
        uint16_t v = (uint16_t)(ext > 0 ? clampf(((&s->p.x)[k] - cb[c * 7 + k]) / ext, 0, 1) * 65535 + 0.5f : 0);
        rec[o++] = (uint8_t)v; rec[o++] = (uint8_t)(v >> 8);
      }
      for (int k = 0; k < 3; k++) rec[o++] = (uint8_t)(clampf((logf(fmaxf(s->s[k], 1e-7f)) - lsmin) / (lsmax - lsmin), 0, 1) * 255 + 0.5f);
      for (int k = 0; k < 4; k++) rec[o++] = (uint8_t)(clampf(s->q[k] * 127.5f + 127.5f, 0, 255) + 0.5f);
      for (int k = 0; k < 3; k++) rec[o++] = (uint8_t)(s->rgb[k] * 255 + 0.5f);
      rec[o++] = (uint8_t)(s->op * 255 + 0.5f);
      if (shd) for (int k = 0; k < 9; k++) rec[o++] = (uint8_t)(int8_t)lrintf(clampf(s->w[k] / wmax, -1, 1) * 127);
      fwrite(rec, 1, (size_t)o, f);
    }
  }
  w32(f, 1); w32(f, (uint32_t)px); w32(f, (uint32_t)py); w32(f, (uint32_t)pz);
  wf(f, p_lo.x); wf(f, p_lo.y); wf(f, p_lo.z); wf(f, p_sp);
  fwrite(probes, sizeof *probes * 28, (size_t)px * py * pz, f);
  w32(f, 1); w32(f, (uint32_t)gx); w32(f, (uint32_t)gy); w32(f, (uint32_t)gz);
  wf(f, g_lo.x); wf(f, g_lo.y); wf(f, g_lo.z); wf(f, g_cell);
  fwrite(solid, 1, ((size_t)gx * gy * gz + 7) / 8, f);
  w32(f, (uint32_t)ntri); if (ntri) fwrite(tris, sizeof *tris * 9, ntri, f);
  long sz = ftell(f);
  if (fclose(f)) die("cannot write the pack");
  fprintf(stderr, "splatpack: wrote %s (%.1f MB: %zu splats in %zu chunks, view term %s)\n", outp, sz / 1e6, nsp, nch, shd ? "kept" : "dropped");
  return 0;
}
