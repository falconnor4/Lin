/* collide.c -- Linden's collision world: what a body cannot pass through, kept apart from what is drawn.

   The world is made of
     boxes       placed by the game (development walls, platforms, placeholders)
     triangles   collision meshes an artist made (an .obj, or the ones a splat pack carries)
     cells       a grid of solid cells a splat pack worked out from its splats -- the fallback for a scene no one
                 made a collision mesh for.  A pack's cells are used only where no mesh covers the scene: loading
                 a collision mesh after them (or a pack that carries one) sets them aside.

   The questions are pure: each is a function of its operands and the world, and the world only changes by the
   calls that build it (made before the game runs, as effects).  So a game asks them from its update -- which
   stays a pure function of the state -- and the answers are the same on every machine, every replay.

     linden_overlap x y z hx hy hz          1 if the box (centre, half sizes) is in anything
     linden_clip x y z hx hy hz axis d      how far the box can move along an axis (0 x, 1 y, 2 z), d at most
                                            (signed), and stay out of everything -- the move a body makes (a
                                            box already in something may move only to where it is free)
     linden_ray ox oy oz dx dy dz tmax      how far along the ray (d need not be a unit) the first thing is, tmax
                                            if nothing is nearer
   and the building calls (effects):
     linden_col_clear                       an empty world
     linden_col_box x0 y0 z0 x1 y1 z1       a box
     linden_col_obj path                    an .obj's triangles (v and f lines; in the game's frame)
     linden_col_mesh v[8n]                  a mesh's triangles, its vertices as linden_mesh takes them (x y z
                                            nx ny nz u v, three a triangle): what a game draws, solid */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "collide.h"

static float fb(int64_t w) { double d; memcpy(&d, &w, 8); return (float)d; }
static int64_t bits_of(double d) { int64_t w; memcpy(&w, &d, 8); return w; }

static float *boxes; static int nbox, cbox;                 /* 6 a box: lo, hi */
static float *tri; static int ntri, ctri;                   /* 9 a triangle */
static int nscene;                                          /* of them, a scene mesh's (below: A SCENE'S MESH) */
/* the triangles' grid: each cell lists the triangles whose box reaches it */
static float tg_cell = 2.0f; static float tg_lo[3]; static int tg_n[3]; static int *tg_start, *tg_list; static int tg_ok;
/* the cells */
static uint8_t *cells; static int cg_n[3]; static float cg_lo[3], cg_cell; static int cg_on;

static int grow(void **p, int *cap, int want, size_t sz) {
  if (want <= *cap) return 1;
  int c = *cap ? *cap : 64; while (c < want) c *= 2;
  void *q = realloc(*p, sz * (size_t)c); if (!q) return 0;
  *p = q; *cap = c; return 1;
}

void col_clear(void) { nbox = 0; ntri = 0; nscene = 0; tg_ok = 0; free(cells); cells = NULL; cg_on = 0; }
int col_add_box(const float lo[3], const float hi[3]) {
  if (!grow((void **)&boxes, &cbox, nbox + 1, sizeof *boxes * 6)) return 0;
  float *b = boxes + nbox * 6;
  for (int k = 0; k < 3; k++) { b[k] = fminf(lo[k], hi[k]); b[3 + k] = fmaxf(lo[k], hi[k]); }
  nbox++; return 1;
}
static void tg_build(void);
/* A SCENE'S MESH and A PIECE'S MESH.  A collision mesh an artist made for the scene (an .obj, a pack's own) covers what
   the worked-out cells cover, better, and they step aside for it; a mesh the game places as a piece of the level (its
   development boxes, l3.col_mesh) stands beside them, and the cells stay. */
static int add_tris(const float *t, int n, int scene) {
  if (n <= 0) return 1;
  if (!grow((void **)&tri, &ctri, ntri + n, sizeof *tri * 9)) return 0;
  memcpy(tri + (size_t)ntri * 9, t, sizeof *tri * 9 * (size_t)n);
  ntri += n; tg_build();                           /* (built here, not at the first question: questions may be asked at once, from threads) */
  if (scene) { nscene += n; cg_on = 0; }
  return 1;
}
int col_add_tris(const float *t, int n) { return add_tris(t, n, 1); }
int col_set_cells(const uint8_t *bits, const int n[3], const float lo[3], float cell) {
  size_t nb = ((size_t)n[0] * n[1] * n[2] + 7) / 8;
  uint8_t *c = malloc(nb ? nb : 1); if (!c) return 0;
  memcpy(c, bits, nb);
  free(cells); cells = c;
  memcpy(cg_n, n, sizeof cg_n); memcpy(cg_lo, lo, sizeof cg_lo); cg_cell = cell;
  cg_on = nscene == 0;
  return 1;
}

static void tg_build(void) {
  free(tg_start); free(tg_list); tg_start = tg_list = NULL; tg_ok = 1;
  if (!ntri) return;
  float lo[3] = { 1e30f, 1e30f, 1e30f }, hi[3] = { -1e30f, -1e30f, -1e30f };
  for (int i = 0; i < ntri * 3; i++) for (int k = 0; k < 3; k++) { float v = tri[i * 3 + k]; if (v < lo[k]) lo[k] = v; if (v > hi[k]) hi[k] = v; }
  tg_cell = 2.0f;
  for (;;) {
    double tot = 1;
    for (int k = 0; k < 3; k++) { tg_n[k] = (int)((hi[k] - lo[k]) / tg_cell) + 1; tot *= tg_n[k]; }
    if (tot <= 4e6) break;
    tg_cell *= 1.5f;
  }
  memcpy(tg_lo, lo, sizeof tg_lo);
  size_t nc = (size_t)tg_n[0] * tg_n[1] * tg_n[2];
  tg_start = calloc(nc + 1, sizeof *tg_start); if (!tg_start) return;
  for (int pass = 0; pass < 2; pass++) {
    for (int t = 0; t < ntri; t++) {
      const float *v = tri + (size_t)t * 9; int a[3], b[3];
      for (int k = 0; k < 3; k++) {
        float l = fminf(v[k], fminf(v[3 + k], v[6 + k])), h = fmaxf(v[k], fmaxf(v[3 + k], v[6 + k]));
        a[k] = (int)((l - tg_lo[k]) / tg_cell); b[k] = (int)((h - tg_lo[k]) / tg_cell);
      }
      for (int z = a[2]; z <= b[2]; z++) for (int y = a[1]; y <= b[1]; y++) for (int x = a[0]; x <= b[0]; x++) {
        size_t c = ((size_t)z * tg_n[1] + y) * tg_n[0] + x;
        if (pass == 0) tg_start[c + 1]++; else tg_list[tg_start[c]++] = t;
      }
    }
    if (pass == 0) {
      for (size_t c = 0; c < nc; c++) tg_start[c + 1] += tg_start[c];
      tg_list = malloc(sizeof *tg_list * (size_t)(tg_start[nc] ? tg_start[nc] : 1)); if (!tg_list) { free(tg_start); tg_start = NULL; return; }
    } else {
      for (size_t c = nc; c > 0; c--) tg_start[c] = tg_start[c - 1];   /* (the fill moved each start to its end) */
      tg_start[0] = 0;
    }
  }
}

/* a box and a triangle: do they meet (the separating axes of Akenine-Moller) */
static int axis_test(const float a[3], const float v0[3], const float v1[3], const float v2[3], const float h[3]) {
  float p0 = a[0] * v0[0] + a[1] * v0[1] + a[2] * v0[2], p1 = a[0] * v1[0] + a[1] * v1[1] + a[2] * v1[2], p2 = a[0] * v2[0] + a[1] * v2[1] + a[2] * v2[2];
  float mn = fminf(p0, fminf(p1, p2)), mx = fmaxf(p0, fmaxf(p1, p2));
  float r = h[0] * fabsf(a[0]) + h[1] * fabsf(a[1]) + h[2] * fabsf(a[2]);
  return !(mn > r || mx < -r);
}
static int box_tri(const float c[3], const float h[3], const float *t) {
  float v0[3], v1[3], v2[3], e[3][3];
  for (int k = 0; k < 3; k++) { v0[k] = t[k] - c[k]; v1[k] = t[3 + k] - c[k]; v2[k] = t[6 + k] - c[k]; }
  for (int k = 0; k < 3; k++) {
    if (fminf(v0[k], fminf(v1[k], v2[k])) > h[k] || fmaxf(v0[k], fmaxf(v1[k], v2[k])) < -h[k]) return 0;
    e[0][k] = v1[k] - v0[k]; e[1][k] = v2[k] - v1[k]; e[2][k] = v0[k] - v2[k];
  }
  float n[3] = { e[0][1] * e[1][2] - e[0][2] * e[1][1], e[0][2] * e[1][0] - e[0][0] * e[1][2], e[0][0] * e[1][1] - e[0][1] * e[1][0] };
  if (!axis_test(n, v0, v1, v2, h)) return 0;
  for (int i = 0; i < 3; i++) for (int j = 0; j < 3; j++) {
    float u[3] = { 0, 0, 0 }; u[i] = 1;
    float a[3] = { u[1] * e[j][2] - u[2] * e[j][1], u[2] * e[j][0] - u[0] * e[j][2], u[0] * e[j][1] - u[1] * e[j][0] };
    if (a[0] == 0 && a[1] == 0 && a[2] == 0) continue;
    if (!axis_test(a, v0, v1, v2, h)) return 0;
  }
  return 1;
}

/* is the box (centre c, half sizes h) in anything */
static int overlap(const float c[3], const float h[3]) {
  for (int i = 0; i < nbox; i++) {
    const float *b = boxes + i * 6;
    if (c[0] + h[0] > b[0] && c[0] - h[0] < b[3] && c[1] + h[1] > b[1] && c[1] - h[1] < b[4] && c[2] + h[2] > b[2] && c[2] - h[2] < b[5]) return 1;
  }
  if (cg_on && cells) {
    int a[3], b[3];
    for (int k = 0; k < 3; k++) {
      a[k] = (int)floorf((c[k] - h[k] - cg_lo[k]) / cg_cell + 1e-4f); b[k] = (int)floorf((c[k] + h[k] - cg_lo[k]) / cg_cell - 1e-4f);
      if (a[k] < 0) a[k] = 0;
      if (b[k] >= cg_n[k]) b[k] = cg_n[k] - 1;
    }
    for (int z = a[2]; z <= b[2]; z++) for (int y = a[1]; y <= b[1]; y++) for (int x = a[0]; x <= b[0]; x++) {
      size_t k = ((size_t)z * cg_n[1] + y) * cg_n[0] + x;
      if (cells[k >> 3] >> (k & 7) & 1) return 1;
    }
  }
  if (ntri) {
    if (!tg_ok || !tg_start) return 0;
    int a[3], b[3];
    for (int k = 0; k < 3; k++) {
      a[k] = (int)floorf((c[k] - h[k] - tg_lo[k]) / tg_cell); b[k] = (int)floorf((c[k] + h[k] - tg_lo[k]) / tg_cell);
      if (a[k] < 0) a[k] = 0;
      if (b[k] >= tg_n[k]) b[k] = tg_n[k] - 1;
      if (a[k] > b[k]) return 0;
    }
    for (int z = a[2]; z <= b[2]; z++) for (int y = a[1]; y <= b[1]; y++) for (int x = a[0]; x <= b[0]; x++) {
      size_t cc = ((size_t)z * tg_n[1] + y) * tg_n[0] + x;
      for (int i = tg_start[cc]; i < tg_start[cc + 1]; i++) if (box_tri(c, h, tri + (size_t)tg_list[i] * 9)) return 1;
    }
  }
  return 0;
}

/* how far the box can go along the axis: in steps no longer than the smallest thing it could pass through (half a
   cell, half its own size), then, from the last free step, halving the distance to the first that is not */
static float clip(const float c0[3], const float h[3], int ax, float d) {
  if (d == 0) return 0;
  if (overlap(c0, h)) {                             /* (already in something: free to leave it, never to go further in) */
    float c[3] = { c0[0], c0[1], c0[2] }; c[ax] += d;
    return overlap(c, h) ? 0 : d;
  }
  float step = fminf(h[ax], 0.25f); if (cg_on) step = fminf(step, cg_cell * 0.5f);
  if (step < 0.01f) step = 0.01f;
  float c[3] = { c0[0], c0[1], c0[2] }, sg = d > 0 ? 1.0f : -1.0f, len = fabsf(d), ok = 0;
  for (;;) {
    float t = fminf(ok + step, len);
    c[ax] = c0[ax] + sg * t;
    if (overlap(c, h)) {
      float lo = ok, hi = t;
      for (int i = 0; i < 12; i++) { float m = 0.5f * (lo + hi); c[ax] = c0[ax] + sg * m; if (overlap(c, h)) hi = m; else lo = m; }
      return sg * lo;
    }
    ok = t;
    if (ok >= len) return d;
  }
}

/* the first thing along a ray */
static float ray(const float o[3], const float d0[3], float tmax) {
  float l = sqrtf(d0[0] * d0[0] + d0[1] * d0[1] + d0[2] * d0[2]); if (!(l > 0)) return tmax;
  float d[3] = { d0[0] / l, d0[1] / l, d0[2] / l }, best = tmax * l;      /* (in the unit direction's lengths) */
  for (int i = 0; i < nbox; i++) {
    const float *b = boxes + i * 6; float t0 = 0, t1 = best;
    for (int k = 0; k < 3; k++) {
      if (fabsf(d[k]) < 1e-12f) { if (o[k] < b[k] || o[k] > b[3 + k]) { t0 = 1; t1 = 0; } continue; }
      float a = (b[k] - o[k]) / d[k], c = (b[3 + k] - o[k]) / d[k]; if (a > c) { float s = a; a = c; c = s; }
      if (a > t0) t0 = a;
      if (c < t1) t1 = c;
    }
    if (t0 <= t1 && t0 < best) best = t0;
  }
  for (int i = 0; i < ntri; i++) {                      /* (Moller-Trumbore; a shot is rare enough to ask them all) */
    const float *t = tri + (size_t)i * 9;
    float e1[3] = { t[3] - t[0], t[4] - t[1], t[5] - t[2] }, e2[3] = { t[6] - t[0], t[7] - t[1], t[8] - t[2] };
    float p[3] = { d[1] * e2[2] - d[2] * e2[1], d[2] * e2[0] - d[0] * e2[2], d[0] * e2[1] - d[1] * e2[0] };
    float det = e1[0] * p[0] + e1[1] * p[1] + e1[2] * p[2]; if (fabsf(det) < 1e-12f) continue;
    float inv = 1 / det, s[3] = { o[0] - t[0], o[1] - t[1], o[2] - t[2] };
    float u = (s[0] * p[0] + s[1] * p[1] + s[2] * p[2]) * inv; if (u < 0 || u > 1) continue;
    float q[3] = { s[1] * e1[2] - s[2] * e1[1], s[2] * e1[0] - s[0] * e1[2], s[0] * e1[1] - s[1] * e1[0] };
    float v = (d[0] * q[0] + d[1] * q[1] + d[2] * q[2]) * inv; if (v < 0 || u + v > 1) continue;
    float tt = (e2[0] * q[0] + e2[1] * q[1] + e2[2] * q[2]) * inv;
    if (tt > 0 && tt < best) best = tt;
  }
  if (cg_on && cells) {                                 /* (a march, half a cell at a time) */
    float st = cg_cell * 0.5f;
    for (float t = 0; t < best; t += st) {
      int x = (int)floorf((o[0] + d[0] * t - cg_lo[0]) / cg_cell), y = (int)floorf((o[1] + d[1] * t - cg_lo[1]) / cg_cell), z = (int)floorf((o[2] + d[2] * t - cg_lo[2]) / cg_cell);
      if (x < 0 || y < 0 || z < 0 || x >= cg_n[0] || y >= cg_n[1] || z >= cg_n[2]) continue;
      size_t k = ((size_t)z * cg_n[1] + y) * cg_n[0] + x;
      if (cells[k >> 3] >> (k & 7) & 1) { best = t; break; }
    }
  }
  return best / l;
}

int col_load_obj(const char *path) {
  FILE *f = fopen(path, "r"); if (!f) return 0;
  float *v = NULL, *t = NULL; int nv = 0, cv = 0, nt = 0, ct = 0, ok = 1; char line[1024];
  while (ok && fgets(line, sizeof line, f)) {
    if (line[0] == 'v' && line[1] == ' ') {
      if (!grow((void **)&v, &cv, nv + 1, sizeof *v * 3)) { ok = 0; break; }
      if (sscanf(line + 2, "%f %f %f", &v[nv * 3], &v[nv * 3 + 1], &v[nv * 3 + 2]) == 3) nv++;
    } else if (line[0] == 'f' && line[1] == ' ') {
      long ix[64]; int k = 0; char *p = line + 2;
      while (*p && k < 64) {
        while (*p == ' ' || *p == '\t') p++;
        if (!*p || *p == '\n' || *p == '\r') break;
        long i = strtol(p, &p, 10); while (*p && *p != ' ' && *p != '\t' && *p != '\n') p++;
        ix[k++] = i < 0 ? nv + i : i - 1;
      }
      for (int j = 1; j + 1 < k; j++) {
        long w[3] = { ix[0], ix[j], ix[j + 1] };
        if (w[0] < 0 || w[1] < 0 || w[2] < 0 || w[0] >= nv || w[1] >= nv || w[2] >= nv) { ok = 0; break; }
        if (!grow((void **)&t, &ct, nt + 1, sizeof *t * 9)) { ok = 0; break; }
        for (int c = 0; c < 3; c++) memcpy(&t[nt * 9 + c * 3], &v[w[c] * 3], sizeof *v * 3);
        nt++;
      }
    }
  }
  fclose(f);
  if (ok) ok = col_add_tris(t, nt);
  free(v); free(t);
  return ok ? nt : 0;
}

/* The questions are QUERIES (src/lin.h): the world changes only by the building calls, which are effects, so a
   compiled unit may ask them where the net would.  (Their answers' kinds, for the unit.) */
int col_query_kind(const char *fn) { return !strcmp(fn, "overlap") ? 1 : !strcmp(fn, "clip") || !strcmp(fn, "ray") ? 4 : 0; }
int col_call(const char *fn, int argc, const int64_t *a, int64_t *out, int *outkind) {
  if (!strcmp(fn, "overlap")) {
    if (argc < 6) return 0;
    float c[3] = { fb(a[0]), fb(a[1]), fb(a[2]) }, h[3] = { fb(a[3]), fb(a[4]), fb(a[5]) };
    *out = overlap(c, h); *outkind = 1;
    return 1;
  }
  if (!strcmp(fn, "clip")) {
    if (argc < 8 || a[6] < 0 || a[6] > 2) return 0;
    float c[3] = { fb(a[0]), fb(a[1]), fb(a[2]) }, h[3] = { fb(a[3]), fb(a[4]), fb(a[5]) };
    float r_ = clip(c, h, (int)a[6], fb(a[7])); *out = bits_of(r_); *outkind = 4;
    return 1;
  }
  if (!strcmp(fn, "ray")) {
    if (argc < 7) return 0;
    float o[3] = { fb(a[0]), fb(a[1]), fb(a[2]) }, d[3] = { fb(a[3]), fb(a[4]), fb(a[5]) };
    *out = bits_of(ray(o, d, fb(a[6]))); *outkind = 4; return 1;
  }
  if (!strcmp(fn, "col_clear")) { col_clear(); *out = 1; *outkind = 1; return 1; }
  if (!strcmp(fn, "col_box")) {
    if (argc < 6) return 0;
    float lo[3] = { fb(a[0]), fb(a[1]), fb(a[2]) }, hi[3] = { fb(a[3]), fb(a[4]), fb(a[5]) };
    *out = col_add_box(lo, hi); *outkind = 1; return 1;
  }
  if (!strcmp(fn, "col_mesh")) {                   /* a mesh's vertices as l3.mesh takes them, 8 floats each, 3 a triangle */
    int nt = argc / 24;
    float *t = malloc(sizeof *t * 9 * (size_t)(nt ? nt : 1));
    if (!t) return 0;
    for (int i = 0; i < nt; i++) for (int c = 0; c < 3; c++) for (int k = 0; k < 3; k++)
      t[i * 9 + c * 3 + k] = fb(a[i * 24 + c * 8 + k]);
    *out = add_tris(t, nt, 0) ? nt : 0; *outkind = 1;
    free(t); return 1;
  }
  if (!strcmp(fn, "col_obj")) {
    if (argc < 1 || !a[0]) return 0;
    *out = col_load_obj((const char *)(intptr_t)a[0]); *outkind = 1; return 1;
  }
  return 0;
}
