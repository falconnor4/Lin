/* binary-trees: build a complete tree of depth 20 and count its nodes */
#include <stdio.h>
#include <stdlib.h>
typedef struct T { struct T *l, *r; } T;
static T *make(long d) { if (d == 0) return NULL; T *t = malloc(sizeof *t); t->l = make(d - 1); t->r = make(d - 1); return t; }
static long check(T *t) { if (!t) return 1; return 1 + check(t->l) + check(t->r); }
static T *pmake(long d, int k) {
  if (k == 0 || d == 0) return make(d);
  T *t = malloc(sizeof *t);
  #pragma omp task shared(t)
  t->l = pmake(d - 1, k - 1);
  t->r = pmake(d - 1, k - 1);
  #pragma omp taskwait
  return t;
}
static long pcheck(T *t, int k) {
  if (k == 0 || !t) return check(t);
  long a, b;
  #pragma omp task shared(a)
  a = pcheck(t->l, k - 1);
  b = pcheck(t->r, k - 1);
  #pragma omp taskwait
  return 1 + a + b;
}
int main(void) { long r; _Pragma("omp parallel") _Pragma("omp single") r = pcheck(pmake(20, 6), 6); printf("%ld\n", r); return 0; }
