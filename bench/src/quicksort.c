/* quicksort of 3M pseudo-random 32-bit ints (branchy integer code) */
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
static void qs(uint32_t *a, int lo, int hi) {
  while (lo < hi) {
    uint32_t p = a[lo + (hi - lo) / 2];
    int i = lo, j = hi;
    while (i <= j) {
      while (a[i] < p) i++;
      while (a[j] > p) j--;
      if (i <= j) { uint32_t t = a[i]; a[i] = a[j]; a[j] = t; i++; j--; }
    }
    if (j - lo < hi - i) { qs(a, lo, j); lo = i; } else { qs(a, i, hi); hi = j; }
  }
}
int main(void) {
  int n = 3000000;
  uint32_t *a = malloc(n * sizeof(uint32_t)), x = 12345;
  for (int i = 0; i < n; i++) { x ^= x << 13; x ^= x >> 17; x ^= x << 5; a[i] = x; }
  qs(a, 0, n - 1);
  uint32_t h = 0;
  for (int i = 0; i < n; i++) { if (i && a[i - 1] > a[i]) { printf("unsorted\n"); return 1; } h = h * 31 + a[i]; }
  printf("quicksort %08x\n", h);
  return 0;
}
