#include <stdio.h>
static long tak(long x, long y, long z) { return y < x ? tak(tak(x - 1, y, z), tak(y - 1, z, x), tak(z - 1, x, y)) : z; }
static long ptak(long x, long y, long z, int d) {
  if (d == 0 || !(y < x)) return tak(x, y, z);
  long a, b, c;
  #pragma omp task shared(a)
  a = ptak(x - 1, y, z, d - 1);
  #pragma omp task shared(b)
  b = ptak(y - 1, z, x, d - 1);
  c = ptak(z - 1, x, y, d - 1);
  #pragma omp taskwait
  return ptak(a, b, c, d - 1);
}
int main(void) { long r; _Pragma("omp parallel") _Pragma("omp single") r = ptak(30, 20, 10, 3); printf("%ld\n", r); return 0; }
