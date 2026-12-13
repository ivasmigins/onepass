### Run time (CPU seconds, best of N, startup-subtracted; x = relative to native)

| workload | native s | native -O2, no autovectorization | onepass (this) | onepass + guard pages | wasmtime Cranelift | wasmtime Winch | V8 Liftoff | wasm3 (interp) | onepass interp |
|---|---|---|---|---|---|---|---|---|---|
| binarytrees | 0.33 | 1.03x | 1.14x | 1.02x | 0.83x | 2.09x | 1.64x | 13.17x | 41.24x |
| coremark | 0.36 | 1.02x | 1.20x | 1.04x | 0.88x | 2.37x | 1.77x | 13.42x | 30.86x |
| fannkuch | 0.11 | 0.97x | 1.09x | 1.06x | 0.90x | 2.12x | 1.40x | 6.69x | 20.37x |
| mandelbrot | 0.43 | 1.01x | 1.91x | 1.90x | 1.04x | 4.86x | 3.45x | 8.34x | 27.82x |
| nbody | 0.41 | 1.11x | 1.58x | 1.35x | 1.13x | 3.19x | 2.13x | 18.58x | 61.58x |
| pb-floyd-warshall | 0.28 | 1.00x | 2.23x | 1.29x | 1.07x | 4.68x | 2.58x | 27.56x | 61.42x |
| pb-gemm | 0.15 | 2.34x | 5.31x | 3.07x | 2.61x | 8.57x | 5.23x | 41.40x | 170.74x |
| pb-jacobi-2d | 0.14 | 2.05x | 5.21x | 3.43x | 2.76x | 7.46x | 4.59x | 56.98x | 133.01x |
| pb-lu | 0.43 | 1.27x | 2.17x | 1.73x | 1.30x | 3.37x | 2.75x | 14.87x | 63.95x |
| pb-seidel-2d | 0.48 | 1.00x | 1.14x | 1.12x | 1.00x | 1.40x | 1.32x | 2.38x | 7.28x |
| quicksort | 0.32 | 1.00x | 1.30x | 1.29x | 1.04x | 2.10x | 1.60x | 4.64x | 11.98x |
| sha256 | 0.30 | 1.00x | 1.45x | 1.27x | 1.17x | 2.98x | 4.63x | 12.55x | 43.79x |
| spectral | 0.21 | 1.02x | 1.88x | 1.87x | 1.06x | 1.88x | 4.23x | 9.39x | 31.27x |
| sqlite | 0.38 | 0.99x | 1.72x | 1.55x | 1.38x | 3.10x | 2.54x | 15.18x | 70.21x |
| **geomean** | | **1.15x** | **1.81x** | **1.52x** | **1.21x** | **3.12x** | **2.57x** | **12.89x** | **40.61x** |

reps: {'cranelift': 9, 'liftoff': 9, 'native': 9, 'native-novec': 9, 'onepass': 9, 'onepass-guard': 9, 'onepass-interp': 3, 'wasm3': 3, 'winch': 9}; startup medians (s): cranelift 0.006, liftoff 0.087, native 0.003, native-novec 0.003, onepass 0.003, onepass-guard 0.003, onepass-interp 0.003, wasm3 0.004, winch 0.005
load avg at start/end: 2.7 / 2.3

Median-based CPU geomean vs native: native -O2, no autovectorization 1.21x, onepass (this) 1.90x, onepass + guard pages 1.49x, wasmtime Cranelift 1.21x, wasmtime Winch 3.21x, V8 Liftoff 2.47x, wasm3 (interp) 14.71x, onepass interp 45.93x

Wall-clock (best of N) geomean vs native: native -O2, no autovectorization 1.15x, onepass (this) 1.82x, onepass + guard pages 1.52x, wasmtime Cranelift 1.20x, wasmtime Winch 3.12x, V8 Liftoff 2.56x, wasm3 (interp) 12.93x, onepass interp 40.73x

CoreMark (20000 iterations) CPU s: wasmtime Cranelift 0.314, V8 Liftoff 0.628, native clang -O2 0.356, native -O2, no autovectorization 0.362, onepass (this) 0.428, onepass + guard pages 0.372, onepass interp 10.979, wasm3 (interp) 4.775, wasmtime Winch 0.844

### Compile time (ms, best of N) and throughput

| module | KB | onepass (this) | onepass (process delta) | V8 Liftoff | V8 Liftoff (1 thread) | wasmtime Winch | Winch (1 thread) | wasmtime Cranelift | Cranelift (1 thread) |
|---|---|---|---|---|---|---|---|---|---|
| binarytrees | 28 | 0.21 | 0.01 | 0.36 | 0.75 | 0.50 | 1.20 | 5.48 | 11.66 |
| coremark | 42 | 0.29 | 0.22 | 0.37 | 1.00 | 0.70 | 1.91 | 5.74 | 16.42 |
| fannkuch | 20 | 0.15 | -0.08 | 0.35 | 0.61 | 0.50 | 0.87 | 5.37 | 8.85 |
| mandelbrot | 19 | 0.14 | -0.23 | 0.35 | 0.59 | 0.52 | 0.80 | 5.28 | 8.91 |
| nbody | 21 | 0.15 | -0.08 | 0.35 | 0.60 | 0.48 | 1.21 | 5.20 | 9.04 |
| pb-floyd-warshall | 31 | 0.23 | 0.47 | 0.36 | 0.81 | 0.91 | 1.63 | 5.83 | 13.04 |
| pb-gemm | 32 | 0.23 | 0.14 | 0.36 | 0.83 | 0.51 | 1.44 | 5.76 | 12.86 |
| pb-jacobi-2d | 31 | 0.23 | -0.14 | 0.36 | 0.83 | 0.58 | 1.72 | 5.84 | 12.95 |
| pb-lu | 33 | 0.24 | 0.12 | 0.36 | 0.86 | 0.52 | 1.80 | 5.37 | 13.44 |
| pb-seidel-2d | 31 | 0.23 | -0.01 | 0.36 | 0.83 | 0.41 | 1.45 | 5.55 | 12.91 |
| quicksort | 27 | 0.20 | -0.05 | 0.36 | 0.74 | 0.65 | 1.42 | 5.65 | 11.39 |
| sha256 | 26 | 0.19 | -0.04 | 0.36 | 0.72 | 0.39 | 1.14 | 5.35 | 11.01 |
| spectral | 26 | 0.19 | 0.04 | 0.36 | 0.72 | 0.31 | 1.32 | 5.14 | 11.11 |
| sqlite | 1118 | 9.15 | 9.74 | 6.02 | 23.30 | 11.87 | 58.43 | 47.48 | 466.74 |
| **aggregate MB/s** | 1485 | **125.4** | **146.7** | **139.0** | **44.7** | **78.8** | **19.5** | **12.5** | **2.4** |

empty-module process baselines (ms): cranelift 5.2, cranelift-1t 4.8, liftoff 0.1, liftoff-1t 0.1, onepass 0.0, onepass-proc 2.7, winch 4.9, winch-1t 4.7

### TTFI sqlite.wasm (ms, best / median of 7)

native clang -O2 2.3 / 2.6 | wasm3 (interp) 3.9 / 4.1 | onepass interp 6.0 / 6.2 | onepass (this) 12.7 / 12.8 | wasmtime Winch 17.2 / 18.1 | wasmtime Cranelift 53.2 / 56.4 | V8 Liftoff 82.5 / 83.7

### Generated code size (bytes of machine code for defined functions)

| module | wasm code section | onepass | Cranelift | Winch | onepass / Cranelift | Winch / Cranelift |
|---|---|---|---|---|---|---|
| binarytrees | 24944 | 55664 | 36052 | 86456 | 1.54 | 2.40 |
| coremark | 36352 | 82004 | 50260 | 124912 | 1.63 | 2.49 |
| fannkuch | 17072 | 38360 | 26576 | 62256 | 1.44 | 2.34 |
| mandelbrot | 16106 | 35688 | 25624 | 58260 | 1.39 | 2.27 |
| nbody | 17752 | 40176 | 27472 | 63572 | 1.46 | 2.31 |
| pb-floyd-warshall | 27929 | 63536 | 40708 | 98260 | 1.56 | 2.41 |
| pb-gemm | 28423 | 64408 | 41288 | 99132 | 1.56 | 2.40 |
| pb-jacobi-2d | 28078 | 63784 | 40824 | 98492 | 1.56 | 2.41 |
| pb-lu | 29180 | 66052 | 41944 | 101656 | 1.57 | 2.42 |
| pb-seidel-2d | 27967 | 63648 | 40652 | 98300 | 1.57 | 2.42 |
| quicksort | 23863 | 53464 | 35264 | 82880 | 1.52 | 2.35 |
| sha256 | 23062 | 51096 | 33528 | 78308 | 1.52 | 2.34 |
| spectral | 23288 | 51092 | 33584 | 78536 | 1.52 | 2.34 |
| sqlite | 1051322 | 2731520 | 1660728 | 4232140 | 1.64 | 2.55 |
| **geomean** | | | | | **1.53** | **2.39** |

### Ablation (CPU time relative to no optimizations, geomean over workloads)

no optimizations: 1.000 | + locals in registers: 0.577 | + cmp/branch fusion: 0.562 | onepass (this): 0.537 | onepass + guard pages: 0.450

| workload | no optimizations | + locals in registers | + cmp/branch fusion | + immediates (= default) | default + guard pages |
|---|---|---|---|---|---|
| binarytrees | 0.633 | 0.436 | 0.418 | 0.383 | 0.342 |
| coremark | 0.976 | 0.481 | 0.444 | 0.430 | 0.371 |
| fannkuch | 0.234 | 0.131 | 0.129 | 0.125 | 0.121 |
| mandelbrot | 2.348 | 0.833 | 0.836 | 0.824 | 0.829 |
| nbody | 1.415 | 0.721 | 0.714 | 0.647 | 0.552 |
| pb-floyd-warshall | 1.646 | 0.741 | 0.670 | 0.626 | 0.359 |
| pb-gemm | 1.217 | 0.881 | 0.853 | 0.807 | 0.464 |
| pb-jacobi-2d | 1.261 | 0.730 | 0.728 | 0.715 | 0.470 |
| pb-lu | 1.927 | 0.982 | 0.956 | 0.935 | 0.752 |
| pb-seidel-2d | 0.693 | 0.539 | 0.538 | 0.539 | 0.532 |
| quicksort | 0.720 | 0.471 | 0.441 | 0.420 | 0.414 |
| sha256 | 0.908 | 0.475 | 0.499 | 0.436 | 0.380 |
| spectral | 0.509 | 0.391 | 0.389 | 0.390 | 0.388 |
| sqlite | 1.056 | 0.702 | 0.676 | 0.657 | 0.591 |

