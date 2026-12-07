/* binary-trees with every node built: leaves hold their own index (see bintree_distinct.lin) */
#include <stdio.h>
#include <stdlib.h>
typedef struct T { struct T *l, *r; long v; } T;
static T *make(long d, long i) { T *t = malloc(sizeof *t); if (d == 0) { t->l = t->r = NULL; t->v = i; return t; } t->l = make(d - 1, 2 * i); t->r = make(d - 1, 2 * i + 1); return t; }
static long check(T *t) { if (!t->l) return 1 + (t->v & 1); return 1 + check(t->l) + check(t->r); }
int main(void) { printf("%ld\n", check(make(20, 0))); return 0; }
