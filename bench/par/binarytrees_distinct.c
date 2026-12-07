/* binarytrees_distinct, the short-lived trees of each depth built in parallel (see binarytrees_distinct.lin): the sum of every check */
#include <stdio.h>
#include <stdlib.h>
typedef struct T { struct T *l, *r; long v; } T;
static T *make(long d, long i) { T *t = malloc(sizeof *t); if (d == 0) { t->l = t->r = NULL; t->v = i; return t; } t->l = make(d - 1, 2 * i); t->r = make(d - 1, 2 * i + 1); return t; }
static long check(T *t) { long c = !t->l ? 1 + (t->v & 1) : 1 + check(t->l) + check(t->r); free(t); return c; }
int main(void) {
  int mx = 16; long sum = check(make(mx + 1, 0));
  T *longlived = make(mx, 1);
  for (int d = 4; d <= mx; d += 2) { long it = 1L << (mx - d + 4), acc = 0; _Pragma("omp parallel for reduction(+:acc)") for (long i = it; i > 0; i--) acc += check(make(d, i)); sum += acc; }
  sum += check(longlived);
  printf("%ld\n", sum); return 0;
}
