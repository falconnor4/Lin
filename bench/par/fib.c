#include <stdio.h>
static long fib(long n) { return n < 2 ? n : fib(n - 1) + fib(n - 2); }
static long pfib(long n, int d) {
  if (d == 0 || n < 20) return fib(n);
  long a, b;
  #pragma omp task shared(a)
  a = pfib(n - 1, d - 1);
  b = pfib(n - 2, d - 1);
  #pragma omp taskwait
  return a + b;
}
int main(void) { long r; _Pragma("omp parallel") _Pragma("omp single") r = pfib(40, 6); printf("%ld\n", r); return 0; }
