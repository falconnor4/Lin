#include <stdio.h>
static long place(long all, long cols, long d1, long d2, long avail) {
  if (avail == 0) return 0;
  long bit = avail & -avail, nc = cols | bit, n1 = (d1 | bit) << 1, n2 = (d2 | bit) >> 1;
  long here = nc == all ? 1 : place(all, nc, n1, n2, all & ~(nc | n1 | n2));
  return here + place(all, cols, d1, d2, avail ^ bit);
}
static long pplace(long all, long cols, long d1, long d2, long avail, int d) {
  if (d == 0 || avail == 0) return place(all, cols, d1, d2, avail);
  long bit = avail & -avail, nc = cols | bit, n1 = (d1 | bit) << 1, n2 = (d2 | bit) >> 1, here, rest;
  #pragma omp task shared(here)
  here = nc == all ? 1 : pplace(all, nc, n1, n2, all & ~(nc | n1 | n2), d - 1);
  rest = pplace(all, cols, d1, d2, avail ^ bit, d - 1);
  #pragma omp taskwait
  return here + rest;
}
int main(void) { long r; _Pragma("omp parallel") _Pragma("omp single") r = pplace(16383, 0, 0, 0, 16383, 12); printf("%ld\n", r); return 0; }
