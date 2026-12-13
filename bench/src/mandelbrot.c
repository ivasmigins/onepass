/* mandelbrot set, 4000x4000, 50 iterations, bit-packed checksum */
#include <stdio.h>
#include <stdint.h>
int main(void) {
  int w = 4000, h = 4000;
  uint32_t sum = 0;
  for (int y = 0; y < h; y++) {
    uint8_t bits = 0; int bit = 0;
    double ci = 2.0 * y / h - 1.0;
    for (int x = 0; x < w; x++) {
      double cr = 2.0 * x / w - 1.5, zr = 0, zi = 0, tr = 0, ti = 0;
      int i = 0;
      for (; i < 50 && tr + ti <= 4.0; i++) { zi = 2 * zr * zi + ci; zr = tr - ti + cr; tr = zr * zr; ti = zi * zi; }
      bits = (uint8_t)(bits << 1 | (tr + ti <= 4.0));
      if (++bit == 8) { sum = sum * 31 + bits; bits = 0; bit = 0; }
    }
  }
  printf("mandelbrot %08x\n", sum);
  return 0;
}
