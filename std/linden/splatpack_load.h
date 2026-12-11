/* splatpack_load.h -- part of linden3d.c (included there): loading a splat pack, splatpack.c's .lsp.

   linden_splatpack id path what  ->  the splats loaded (0: the pack could not be read)
     what: 1 its splats, as cloud id (drawn by op 25, as any cloud);  2 its light probes, as the light field (what
     lights the meshes);  4 its collision (the cells, and the triangles of its collision mesh) into the collision
     world.  The parts are separate: a game can take a scene's look and give it a collision of its own.

   A pack's colours are what the camera saw.  The engine shows light through its tone curve, so each colour, its
   view term added, becomes the light that the curve, at exposure 1, shows as that colour -- the curve undone, by a
   table (untone_tab, made once).  (The view term is added before the curve is undone, not after: near white the
   curve is steep, and a change there made light would be far too much.)  (So a game drawing a pack sets its
   exposure to 1, and the pack looks as it was captured; the meshes, lit by the pack's probes, which splatpack baked
   in the same light, fit in.) */

/* the light the tone curve shows as display colour c (0..1) at exposure 1 */
static float untone(float c) {
  float y = c <= 0.04045f ? c / 12.92f : powf((c + 0.055f) / 1.055f, 2.4f);      /* (the sRGB curve, undone) */
  if (y > 0.95f) y = 0.95f;                                                       /* (the curve never quite gets to 1) */
  /* y = x (2.51 x + 0.03) / (x (2.43 x + 0.59) + 0.14), solved for x: a quadratic, its root that is not negative */
  float A = 2.43f * y - 2.51f, B = 0.59f * y - 0.03f, C = 0.14f * y;
  float disc = B * B - 4 * A * C; if (disc < 0) disc = 0;
  return fmaxf_((-B - sqrtf(disc)) / (2 * A), 0);
}

#define UNTONE_N 1024
static float untone_tab[UNTONE_N + 2]; static int untone_ok;
static void untone_init(void) {
  if (untone_ok) return;
  for (int i = 0; i <= UNTONE_N; i++) untone_tab[i] = untone((float)i / UNTONE_N);
  untone_tab[UNTONE_N + 1] = untone_tab[UNTONE_N];
  untone_ok = 1;
}
static inline float untone_of(float c) {                         /* (the table, between its entries a line) */
  float k = c * UNTONE_N; if (!(k > 0)) return 0;
  if (k >= UNTONE_N) return untone_tab[UNTONE_N];
  int i = (int)k; float t = k - (float)i;
  return untone_tab[i] + (untone_tab[i + 1] - untone_tab[i]) * t;
}
typedef struct { const uint8_t *p, *e; } Rd;
static int rd(Rd *r, void *dst, size_t n) { if ((size_t)(r->e - r->p) < n) return 0; memcpy(dst, r->p, n); r->p += n; return 1; }
static uint32_t rd32(Rd *r, int *ok) { uint32_t v = 0; if (!rd(r, &v, 4)) *ok = 0; return v; }
static float rdf(Rd *r, int *ok) { float v = 0; if (!rd(r, &v, 4)) *ok = 0; return v; }

static int call_splatpack(int argc, const int64_t *a) {
  if (argc < 3 || !a[1]) return 0;
  int id = (int)a[0]; int64_t what = a[2];
  if (id < 0 || id > 65535) return 0;
  FILE *f = fopen((const char *)(intptr_t)a[1], "rb"); if (!f) return 0;
  fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
  uint8_t *buf = sz > 0 ? malloc((size_t)sz) : NULL;
  if (!buf || fread(buf, 1, (size_t)sz, f) != (size_t)sz) { fclose(f); free(buf); return 0; }
  fclose(f);
  Rd r = { buf, buf + sz }; int ok = 1;
  char magic[4];
  if (!rd(&r, magic, 4) || memcmp(magic, "LSP1", 4) || rd32(&r, &ok) != 1) { free(buf); return 0; }
  uint32_t n = rd32(&r, &ok), nch = rd32(&r, &ok), shd = rd32(&r, &ok);
  float lsmin = rdf(&r, &ok), lsmax = rdf(&r, &ok), wmax = rdf(&r, &ok);
  size_t rec = shd ? 26 : 17;
  if (!ok || n > 0x7fffffff / 2 || nch > n + 1 || (size_t)(r.e - r.p) < (size_t)nch * 36 + (size_t)n * rec) { free(buf); return 0; }
  const uint8_t *ch = r.p; r.p += (size_t)nch * 36;
  const uint8_t *sp = r.p; r.p += (size_t)n * rec;
  int loaded = (int)n;
  if (what & 1) {
    if (!grow((void **)&clouds, &nclouds, id + 1, sizeof *clouds)) { free(buf); return 0; }
    Splat *s = malloc(sizeof *s * (size_t)(n + 1)); float *w = malloc(sizeof *w * 9 * (size_t)(n + 1));
    if (!s || !w) { free(s); free(w); free(buf); return 0; }
    untone_init();
    for (uint32_t c = 0; c < nch; c++) {
      uint32_t first, count; float lo[3], hi[3];
      memcpy(&first, ch + c * 36, 4); memcpy(&count, ch + c * 36 + 4, 4); memcpy(lo, ch + c * 36 + 8, 12); memcpy(hi, ch + c * 36 + 20, 12);
      if ((uint64_t)first + count > n) { free(s); free(w); free(buf); return 0; }
      for (uint32_t i = first; i < first + count; i++) {
        const uint8_t *q = sp + (size_t)i * rec; Splat *t = &s[i];
        float p[3];
        for (int k = 0; k < 3; k++) { uint16_t v = (uint16_t)(q[k * 2] | q[k * 2 + 1] << 8); p[k] = lo[k] + (hi[k] - lo[k]) * (float)v / 65535.0f; }
        t->p = v3(p[0], p[1], p[2]);
        float sc[3]; for (int k = 0; k < 3; k++) sc[k] = expf(lsmin + (lsmax - lsmin) * (float)q[6 + k] / 255.0f);
        splat_cov(t, sc[0], sc[1], sc[2], ((float)q[9] - 127.5f) / 127.5f, ((float)q[10] - 127.5f) / 127.5f, ((float)q[11] - 127.5f) / 127.5f, ((float)q[12] - 127.5f) / 127.5f);
        t->alb = v3((float)q[13] / 255.0f, (float)q[14] / 255.0f, (float)q[15] / 255.0f);   /* (as seen: made light per frame) */
        t->op = (float)q[16] / 255.0f; t->irr = v3(0, 0, 0);
        for (int k = 0; k < 9; k++) w[(size_t)i * 9 + k] = shd ? (float)(int8_t)q[17 + k] / 127.0f * wmax : 0;
      }
    }
    Cloud *cl = &clouds[id];
    free(cl->s); free(cl->w);
    cl->s = s; cl->w = w; cl->n = (int)n; cl->lit = 0; cl->baked = 1; cloud_gen++;
    cloud_bounds(cl);
  }
  /* the probes */
  uint32_t hp = rd32(&r, &ok);
  if (ok && hp) {
    uint32_t nx = rd32(&r, &ok), ny = rd32(&r, &ok), nz = rd32(&r, &ok);
    float o[3], spc;                                    /* (one read a statement: an initializer's order is not C's to keep) */
    for (int k = 0; k < 3; k++) o[k] = rdf(&r, &ok);
    spc = rdf(&r, &ok);
    size_t np = (size_t)nx * ny * nz;
    if (!ok || !np || np > 4000000 || (size_t)(r.e - r.p) < np * 112) { free(buf); return 0; }
    if (what & 2) {
      float *c = malloc(sizeof *c * 27 * np), *v = malloc(sizeof *v * np);
      if (!c || !v) { free(c); free(v); free(buf); return 0; }
      for (size_t i = 0; i < np; i++) {
        float pr[28]; memcpy(pr, r.p + i * 112, 112);
        for (int chn = 0; chn < 3; chn++) for (int k = 0; k < 9; k++) c[i * 27 + chn * 9 + k] = pr[chn * 9 + k] * SH_A[k] * SH_Y[k] * SH_Y[k] / (float)M_PI;
        v[i] = pr[27];
      }
      free(lf.c); free(lf.valid);
      lf.c = c; lf.valid = v; lf.nx = (int)nx; lf.ny = (int)ny; lf.nz = (int)nz;
      lf.o = v3(o[0], o[1], o[2]); lf.sp = spc > 0 ? spc : 1; lf.on = 1; lf_gen++;
    }
    r.p += np * 112;
  }
  /* the collision */
  uint32_t hg = rd32(&r, &ok);
  if (ok && hg) {
    int gn[3]; float glo[3], cell;
    for (int k = 0; k < 3; k++) gn[k] = (int)rd32(&r, &ok);
    for (int k = 0; k < 3; k++) glo[k] = rdf(&r, &ok);
    cell = rdf(&r, &ok);
    size_t nb = ((size_t)gn[0] * gn[1] * gn[2] + 7) / 8;
    if (!ok || gn[0] <= 0 || gn[1] <= 0 || gn[2] <= 0 || (size_t)(r.e - r.p) < nb) { free(buf); return 0; }
    if (what & 4) col_set_cells(r.p, gn, glo, cell);
    r.p += nb;
  }
  uint32_t nt = rd32(&r, &ok);
  if (ok && nt && (size_t)(r.e - r.p) >= (size_t)nt * 36 && (what & 4)) {
    float *t = malloc(sizeof *t * 9 * nt);
    if (t) { memcpy(t, r.p, sizeof *t * 9 * nt); col_add_tris(t, (int)nt); free(t); }
  }
  free(buf);
  return loaded > 0 ? loaded : 1;
}
