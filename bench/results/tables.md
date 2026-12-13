### Run time (CPU seconds, startup-subtracted median; x = relative to native)

| workload | native s | onepass (this) | onepass + guard pages | wasmtime Cranelift | wasmtime Winch | V8 Liftoff | wasm3 (interp) | onepass interp |
|---|---|---|---|---|---|---|---|---|
| binarytrees | 0.35 | 1.73x | 1.02x | 0.92x | 3.08x | 2.45x | 9.44x | 31.07x |
| coremark | 0.57 | 1.17x | 1.05x | 0.87x | 2.04x | 1.82x | 9.75x | 20.27x |
| fannkuch | 0.14 | 1.41x | 1.42x | 1.20x | 2.76x | 2.16x | 6.42x | 22.69x |
| mandelbrot | 0.50 | 1.92x | 2.55x | 1.00x | 4.52x | 4.74x | 5.94x | 24.91x |
| nbody | 0.65 | 1.54x | 1.29x | 1.12x | 3.07x | 2.12x | 7.94x | 35.55x |
| pb-floyd-warshall | 0.48 | 2.08x | 1.06x | 0.95x | 3.51x | 2.41x | 16.29x | 35.33x |
| pb-gemm | 0.25 | 5.34x | 3.07x | 2.50x | 7.77x | 3.67x | 26.25x | 90.83x |
| pb-jacobi-2d | 0.17 | 6.29x | 4.20x | 4.25x | 10.00x | 6.04x | 29.19x | 98.11x |
| pb-lu | 0.69 | 1.53x | 1.70x | 0.84x | 3.36x | 2.83x | 9.50x | 33.85x |
| pb-seidel-2d | 0.81 | 1.06x | 1.08x | 0.83x | 1.31x | 1.26x | 1.92x | 5.73x |
| quicksort | 0.45 | 1.22x | 1.46x | 1.18x | 1.95x | 1.61x | 3.31x | 9.27x |
| sha256 | 0.45 | 1.26x | 1.32x | 1.15x | 2.46x | 4.83x | 16.21x | 27.47x |
| spectral | 0.34 | 1.92x | 1.95x | 0.68x | 1.88x | 4.39x | 5.97x | 25.74x |
| sqlite | 0.89 | 1.32x | 1.34x | 0.99x | 2.21x | 2.01x | 6.49x | 33.64x |
| **geomean** | | **1.80x** | **1.59x** | **1.15x** | **3.04x** | **2.73x** | **8.65x** | **27.87x** |

reps: {'cranelift': 5, 'liftoff': 5, 'native': 5, 'onepass': 5, 'onepass-guard': 5, 'onepass-interp': 3, 'wasm3': 3, 'winch': 5}; startup medians (s): cranelift 0.009, liftoff 0.121, native 0.005, onepass 0.004, onepass-guard 0.005, onepass-interp 0.005, wasm3 0.006, winch 0.009
load avg at start/end: 77.6 / 2.6

Wall-clock geomean vs native: onepass (this) 1.71x, onepass + guard pages 1.49x, wasmtime Cranelift 1.09x, wasmtime Winch 2.88x, V8 Liftoff 2.57x, wasm3 (interp) 8.14x, onepass interp 26.70x

CoreMark (20000 iterations) CPU s: wasmtime Cranelift 0.500, V8 Liftoff 1.044, native clang -O2 0.572, onepass (this) 0.669, onepass + guard pages 0.602, onepass interp 11.604, wasm3 (interp) 5.582, wasmtime Winch 1.168

