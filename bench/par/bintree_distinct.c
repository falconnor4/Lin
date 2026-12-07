/* bintree_distinct, with the two subtrees built and checked as tasks down to a cutoff */
#include <stdio.h>
#include <stdlib.h>
typedef struct T { struct T *l, *r; long v; } T;
static T *make(long d, long i) { T *t = malloc(sizeof *t); if (d == 0) { t->l = t->r = NULL; t->v = i; return t; } t->l = make(d - 1, 2 * i); t->r = make(d - 1, 2 * i + 1); return t; }
static long check(T *t) { if (!t->l) return 1 + (t->v & 1); return 1 + check(t->l) + check(t->r); }
static T *pmake(long d, long i, int k) {
  if (k == 0 || d == 0) return make(d, i);
  T *t = malloc(sizeof *t); t->v = 0;
  #pragma omp task shared(t)
  t->l = pmake(d - 1, 2 * i, k - 1);
  t->r = pmake(d - 1, 2 * i + 1, k - 1);
  #pragma omp taskwait
  return t;
}
static long pcheck(T *t, int k) {
  if (k == 0 || !t->l) return check(t);
  long a, b;
  #pragma omp task shared(a)
  a = pcheck(t->l, k - 1);
  b = pcheck(t->r, k - 1);
  #pragma omp taskwait
  return 1 + a + b;
}
int main(void) { long r; _Pragma("omp parallel") _Pragma("omp single") r = pcheck(pmake(20, 0, 6), 6); printf("%ld\n", r); return 0; }
