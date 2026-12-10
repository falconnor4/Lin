/* collide.h -- Linden's collision world (collide.c): the calls that build it, for whoever loads one */
#ifndef LINDEN_COLLIDE_H
#define LINDEN_COLLIDE_H
#include <stdint.h>
void col_clear(void);
int col_add_box(const float lo[3], const float hi[3]);
int col_add_tris(const float *tris, int n);                      /* 9 floats a triangle */
int col_set_cells(const uint8_t *bits, const int n[3], const float lo[3], float cell);
int col_load_obj(const char *path);
/* the calls (linden_ stripped): 1 if fn is one of them */
int col_call(const char *fn, int argc, const int64_t *args, int64_t *out, int *outkind);
int col_query_kind(const char *fn);   /* the kind of a question's answer (1 int, 4 float): 0 if fn is not one */
#endif
