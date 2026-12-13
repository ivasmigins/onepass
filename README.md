# onepass

**A single-pass WebAssembly-to-AArch64 JIT in ~3,900 lines of dependency-free C11, with its own hand-written assembler.**

On an Apple M5 Pro, onepass compiles a 1.12 MB SQLite module in **9.1 ms on one thread (122 MB/s)**, 2.6x faster
than V8 Liftoff and 6.4x faster than wasmtime Winch when they are also restricted to one thread, and the code it emits
runs at **1.52x native** (guard-page mode; 1.81x with explicit bounds checks) as a geomean over 14 workloads, versus
**2.57x for V8 Liftoff and 3.12x for wasmtime Winch**. It passes **100% of the 19,135 binary-format commands** of the
official spec test suite on the interpreter, the JIT and the guard-page JIT.

<sub>All numbers in this README: Apple M5 Pro (6 Super + 12 Performance cores, 48 GB), macOS 27.0.1, measured on
2026-12-13. Engines: wasmtime 51.0.1 (Cranelift and Winch), node v26.11.1 (V8 Liftoff, tier-up disabled), wasm3
v0.9.0, Apple clang 21 for native. Workloads built with wasi-sdk 35 at `-O2`. See Methodology.</sub>

![Run time relative to native](figures/runtime.png)

## What is in here

| Component | File | Notes |
|---|---|---|
| Binary decoder + validator | `src/decode.c` | Wasm 1.0 (MVP) + sign-extension + non-trapping float-to-int. One pass; also records per-local loop-weighted use counts and per-function stack/call facts for the JIT. |
| Interpreter | `src/interp.c` | Plain `switch` over the raw bytecode with a side table for block ends. It is the differential oracle, not a fast interpreter. |
| AArch64 assembler | `src/a64.h` | Header-only encoder (integer, logical/bitmask immediates, bitfield, loads/stores, branches, FP, conversions). Every encoder is golden-tested against `clang -c` + `otool -tv`. |
| Single-pass JIT | `src/jit.c` | One forward pass per function, no IR. Details below. |
| Runtime | `src/runtime.c` | Instantiation (1.0 semantics), linear memory, tables, traps via `setjmp`/`longjmp`, guard-page mode. |
| WASI | `src/wasi.c` | `wasi_snapshot_preview1` subset: `fd_write`, `fd_read`(stdin), `clock_time_get`, `args_*`, `environ_*`, `proc_exit`, `random_get`, ... Everything else returns `ENOSYS`. |
| CLI | `src/main.c` | `onepass run`, `onepass compile` (timing / `--dump`), `onepass validate`. |

## Build and run

Requirements: macOS on Apple silicon, Apple clang, `make`. Tests additionally need `wabt` (`brew install wabt`);
benchmarks need `wasmtime`, `wasm3` (`brew install wasmtime wasm3`), `node`, and `uv`.

```sh
make                                   # build/onepass, build/spectest, build/fuzz, build/test_a64 (warning-free, -Wall -Wextra)
build/onepass run prog.wasm args...    # JIT (default)
build/onepass run --interp prog.wasm   # reference interpreter
build/onepass run --guard prog.wasm    # JIT with guard-page bounds checks
build/onepass compile --repeat 21 prog.wasm        # compile-time measurement (JSON)
scripts/disasm.sh prog.wasm some_export            # look at the generated code

scripts/fetch_deps.sh   # wasi-sdk 35, pinned spec tests, CoreMark, PolyBench/C, SQLite -> third_party/ (git-ignored)
make test               # encoder golden tests, trap tests, 2000-module fuzz, spec suite
make bench              # build workloads, check outputs, run all benchmarks (about 45 min on an idle M5 Pro)
uv venv .venv && uv pip install --python .venv/bin/python matplotlib && .venv/bin/python bench/plot.py
```

## Design

**One pass, no IR.** The compiler walks each function body once, front to back, and emits AArch64 machine
words straight into a buffer through `a64.h`. There is no SSA, no liveness analysis and no second walk; the
only lookahead is a set of facts the validator already computed while checking the body (maximum operand-stack
depth, maximum outgoing argument count, whether the function calls anything, and a loop-weighted use count
per local).

**Abstract operand stack.** Wasm's value stack is simulated at compile time. Each entry is one of

| kind | meaning |
|---|---|
| `K_CONST` | a known constant; folded into immediate operands (`add w0, w1, #12`, bitmask-immediate `and`, `cmp #imm`, address offsets) when it fits the encoding |
| `K_LOCAL` | a lazy read of a local: no copy is made until something forces it (or the local is overwritten while the read is still pending) |
| `K_REG` | a value in one of 16 integer (`x0`-`x15`) / 22 FP (`d0`-`d7`, `d16`-`d29`) caller-saved temporaries |
| `K_MEM` | spilled to the entry's fixed slot in the frame |
| `K_FLAGS` | an `i32` boolean that still lives in NZCV: `i32.lt_u` followed by `br_if` / `if` / `select` becomes `cmp` + `b.cond` / `csel` with no `cset` |

At block boundaries the state is made canonical (everything below the block's base flushed to its slot,
the block result in `x0`/`d0`), which keeps merges trivial at the cost of some extra moves.

**Register conventions.** `x19` = instance, `x20` = linear-memory base, `x21` = memory size, `x22`–`x28` and
`d8`–`d15` hold the hottest locals (ranked by the validator's use counts, each use weighted by `8^loop_depth`),
`x16`/`x17`/`d30`/`d31` are scratch. Calls pass arguments in `x0`–`x7`/`d0`–`d7` then on the stack, with a small
parallel-move resolver so argument shuffles never clobber each other.

**Memory safety, two ways.** By default every access is checked explicitly
(`add x16, addr, #(offset+size); cmp x16, x21; b.hi trap`), with all trap paths emitted out of line at the end of
the function. With `--guard`, each memory reserves 8 GiB + 64 KiB of address space (`PROT_NONE` beyond the
current size), so any 32-bit address plus 32-bit offset lands in the reservation; the check is dropped, and a
`SIGSEGV`/`SIGBUS` handler that finds the faulting `pc` inside JIT code rewrites it to a per-module landing pad
that raises the "out of bounds memory access" trap. `memory.grow` just `mprotect`s more of the reservation.

**Calls.** Direct calls are `bl` with relocation patched at the end. `call_indirect` loads a 32-byte table entry
`{signature id, function index, code, instance}`, compares the canonical signature id (a process-wide registry, so
structurally equal types from different modules match), checks bounds and null, and calls straight into the code
pointer when the entry belongs to the same instance; entries imported from other instances go through a
marshalling thunk. Host functions (WASI) are reached through per-import thunks. Every prologue compares `sp`
against a stack limit stored in the instance, so deep recursion becomes the "call stack exhausted" trap instead
of a crash.

**W^X.** Code is written into a `MAP_JIT` region with `pthread_jit_write_protect_np(0)`, flipped back to
execute-only, and `sys_icache_invalidate`d before use.

This is what the default configuration emits for a small summing loop (`examples/sum.wat`; reproduce with
`wat2wasm examples/sum.wat -o sum.wasm && scripts/disasm.sh sum.wasm sum`):

```wat
(loop $l
  (br_if $done (i32.eqz (local.get $n)))
  (local.set $s (i32.add (local.get $s) (i32.load offset=8 (local.get $p))))
  (local.set $p (i32.add (local.get $p) (i32.const 4)))
  (local.set $n (i32.sub (local.get $n) (i32.const 1)))
  (br $l))
```

```asm
loop:  cmp   w23, #0x0          ; i32.eqz + br_if fused into cmp/b.eq
       b.eq  done
       add   x16, x22, #0xc     ; explicit bounds check: p + 8 + 4 <= mem_size
       cmp   x16, x21
       b.hi  oob_trap           ; out-of-line trap stub
       add   x16, x20, x22
       ldr   w0, [x16, #0x8]
       add   w0, w24, w0        ; s, p, n live in callee-saved x24, x22, x23
       mov   x24, x0
       add   w0, w22, #0x4      ; constant folded into the immediate
       mov   x22, x0
       sub   w0, w23, #0x1
       mov   x23, x0
       b     loop
```

The three `mov`s are the price of a single pass: the result of `i32.add` is produced before the compiler sees the
`local.set` that consumes it. Retargeting the last instruction's destination register would remove them; it is
not implemented (see Limitations).

## Results

### Run time

CPU time (user+sys) of a whole process, best of 9 interleaved runs (3 for the two interpreters), minus that
engine's startup time on an empty WASI program; relative to `clang -O2` native code. Every row's output was checked
against native (see Correctness).

| workload | native (s) | native, no autovec | **onepass** | **onepass + guard** | Cranelift | Winch | V8 Liftoff | wasm3 | onepass interp |
|---|---|---|---|---|---|---|---|---|---|
| binarytrees | 0.334 | 1.03x | **1.14x** | **1.02x** | 0.83x | 2.09x | 1.64x | 13.17x | 41.24x |
| coremark | 0.356 | 1.02x | **1.20x** | **1.04x** | 0.88x | 2.37x | 1.77x | 13.42x | 30.86x |
| fannkuch | 0.115 | 0.97x | **1.09x** | **1.06x** | 0.90x | 2.12x | 1.40x | 6.69x | 20.37x |
| mandelbrot | 0.428 | 1.01x | **1.91x** | **1.90x** | 1.04x | 4.86x | 3.45x | 8.34x | 27.82x |
| nbody | 0.408 | 1.11x | **1.58x** | **1.35x** | 1.13x | 3.19x | 2.13x | 18.58x | 61.58x |
| pb-floyd-warshall | 0.279 | 1.00x | **2.23x** | **1.29x** | 1.07x | 4.68x | 2.58x | 27.56x | 61.42x |
| pb-gemm | 0.151 | 2.34x | **5.31x** | **3.07x** | 2.61x | 8.57x | 5.23x | 41.40x | 170.74x |
| pb-jacobi-2d | 0.136 | 2.05x | **5.21x** | **3.43x** | 2.76x | 7.46x | 4.59x | 56.98x | 133.01x |
| pb-lu | 0.429 | 1.27x | **2.17x** | **1.73x** | 1.30x | 3.37x | 2.75x | 14.87x | 63.95x |
| pb-seidel-2d | 0.475 | 1.00x | **1.14x** | **1.12x** | 1.00x | 1.40x | 1.32x | 2.38x | 7.28x |
| quicksort | 0.321 | 1.00x | **1.30x** | **1.29x** | 1.04x | 2.10x | 1.60x | 4.64x | 11.98x |
| sha256 | 0.300 | 1.00x | **1.45x** | **1.27x** | 1.17x | 2.98x | 4.63x | 12.55x | 43.79x |
| spectral | 0.208 | 1.02x | **1.88x** | **1.87x** | 1.06x | 1.88x | 4.23x | 9.39x | 31.27x |
| sqlite | 0.381 | 0.99x | **1.72x** | **1.55x** | 1.38x | 3.10x | 2.54x | 15.18x | 70.21x |
| **geomean** | | **1.15x** | **1.81x** | **1.52x** | **1.21x** | **3.12x** | **2.57x** | **12.89x** | **40.61x** |

Engine settings: onepass `run --jit` (all optimizations) and `run --jit --guard`; Cranelift and Winch are
precompiled with `wasmtime compile -C compiler=cranelift|winch` and run with `wasmtime run --allow-precompiled`
(compile time excluded); V8 Liftoff is `node --liftoff --liftoff-only --no-wasm-tier-up --no-wasm-dynamic-tiering
--no-wasm-lazy-compilation` running the module through `node:wasi` (eager compilation included in the run);
wasm3 runs the `.wasm` directly. "native, no autovec" adds `-fno-vectorize -fno-slp-vectorize`: the two
PolyBench kernels where every Wasm engine is 2.5x+ behind (`gemm`, `jacobi-2d`) are the ones clang vectorizes with
NEON, which Wasm 1.0 cannot express.

CoreMark 1.0 (20,000 iterations, iterations/s derived from that CPU time): native 56212, **onepass 46677**,
**onepass + guard 53828**, Cranelift 63780, Liftoff 31847, Winch 23701, wasm3 4188, onepass interpreter 1822.

Observations:

- With guard pages onepass is faster than both Liftoff and Winch on all 14 workloads (on `spectral` by under 1% over
  Winch). Liftoff and Winch also rely on guard regions, so this is the like-for-like column. With explicit checks
  it still wins 11 of 14, loses `gemm` and `jacobi-2d` to Liftoff, and ties Winch on `spectral`.
  Explicit bounds checks cost 19% on the geomean; nested-loop array code (`floyd-warshall` 2.23x vs 1.29x,
  `gemm`, `jacobi-2d`) pays the most.
- Cranelift is the bar a single-pass compiler cannot reach: global register allocation, LICM, and no flushing at
  block boundaries. onepass + guard is 1.26x behind it on the geomean. On `binarytrees`, `coremark` and `fannkuch`
  Cranelift even beats the native build (for `binarytrees` the native binary uses macOS `malloc` while the Wasm
  build uses wasi-libc's dlmalloc; the other two were not investigated).
- With guard pages, `mandelbrot` and `spectral` are where onepass trails Cranelift most (1.9x vs 1.0x native). Both
  are short floating-point inner loops; they have not been profiled in detail, but they are the kind of code where
  the extra moves and block-boundary flushes shown above matter most.

### Compile throughput and time to first instruction

![Compile throughput and TTFI](figures/compile_ttfi.png)

Compiling `sqlite.wasm` (SQLite 3.55.0 + a small driver, 1,117,663 bytes, 1,051,322 of them code), best / median of 7:

| engine | threads | compile time (ms) | MB/s (best) |
|---|---|---|---|
| **onepass (decode + validate + compile + instantiate)** | 1 | **9.1 / 9.2** | **122** |
| V8 Liftoff | parallel | 6.0 / 6.4 | 186 |
| V8 Liftoff `--single-threaded` | 1 | 23.3 / 23.5 | 48 |
| wasmtime Winch | parallel | 11.9 / 12.4 | 94 |
| wasmtime Winch `-C parallel-compilation=n` | 1 | 58.4 / 58.8 | 19 |
| wasmtime Cranelift | parallel | 47.5 / 50.3 | 24 |
| wasmtime Cranelift `-C parallel-compilation=n` | 1 | 466.7 / 469.7 | 2.4 |

Of onepass's ~9 ms, roughly 3.4 ms is decoding + validation and 5.9 ms is code generation and instantiation
(one `--repeat 21` run). On the 13 small modules (19-42 KB) onepass takes 0.14-0.29 ms in-process and V8 Liftoff
0.35-0.37 ms (parallel) / 0.59-1.00 ms (single-threaded); wasmtime's process-level numbers for modules that small are
below the noise of process startup and are not reported. Full per-module data: `bench/results/compile.json`.

Time to first instruction is the wall time of a complete process that loads `sqlite.wasm`, compiles it,
instantiates it and runs a `main` that returns immediately (no caches; best / median of 7):

| native | wasm3 | onepass interp | **onepass JIT** | Winch | Cranelift | V8 Liftoff |
|---|---|---|---|---|---|---|
| 2.3 / 2.6 ms | 3.9 / 4.1 ms | 6.0 / 6.2 ms | **12.7 / 12.8 ms** | 17.2 / 18.1 ms | 53.2 / 56.4 ms | 82.5 / 83.7 ms |

Running an empty module the same way takes 2.4 ms in onepass, 5.1-5.2 ms in wasmtime and 75.5 ms in node (best of
7), so the Liftoff figure is mostly node itself. wasm3 compiles lazily, function by function, which is why it starts fastest.

### Generated code size

Bytes of machine code for the module's defined functions (onepass: sum of function bodies including their
out-of-line trap stubs; Cranelift/Winch: sum of `wasm[0]::function[N]` symbol sizes in the `.cwasm`, measured with
`llvm-nm -S`). Geomean over the 14 modules: **onepass emits 1.53x the code of Cranelift, Winch 2.39x**; for
`sqlite.wasm` that is 2.73 MB (onepass) vs 1.66 MB (Cranelift) vs 4.23 MB (Winch), i.e. 2.6 bytes of AArch64 per
byte of Wasm code. V8's code size is not reported (no comparable way to extract it).

### Ablation

What each single-pass optimization buys (onepass JIT, CPU time best of 9, geomean over the 14 workloads, relative to
all optimizations off; each row adds one switch to the previous via `--opt=`):

| configuration | relative time | step speedup |
|---|---|---|
| no optimizations (locals in the frame, constants materialized, `cset` + `cbnz` for every branch) | 1.000 | |
| + hottest locals in callee-saved registers | 0.577 | 1.73x |
| + compare/branch fusion via `K_FLAGS` | 0.562 | 1.03x |
| + immediate operand folding (= default) | 0.537 | 1.05x |
| default + guard pages instead of explicit bounds checks | 0.450 | 1.19x |

Register-allocating locals is by far the biggest single win (up to 2.8x on `mandelbrot`); dropping explicit bounds
checks is second and matters most for array-heavy loops (`floyd-warshall` 1.74x, `gemm` 1.74x). Per-workload
numbers: `bench/results/tables.md`.


### Methodology

- **Isolation of compile time.** onepass: in-process monotonic clock around decode+validate and
  compile+instantiate, median of 11 repeats per process, best of 7 processes. V8 Liftoff: in-process `performance.now()` around
  `new WebAssembly.Module(bytes)` with lazy compilation and tier-up disabled, one fresh node process per sample.
  wasmtime: no in-process hook is available from the CLI, so the time is the wall time of `wasmtime compile -C
  compiler=X -C cache=n` minus the same command on an empty module (median), which subtracts process start and
  engine setup but still includes writing the `.cwasm`. The same delta method applied to onepass gives 9.7 ms vs
  9.1 ms in-process on SQLite, so the two methods agree to within ~10%.
- **Run time.** Every (workload, engine) pair is a fresh process; all pairs of one round are shuffled and rounds
  are interleaved so drifts in machine load hit every engine alike. CPU time comes from `wait4` rusage. The M5 Pro
  has two classes of fast cores (6 "Super", 12 "Performance") and macOS cannot pin a process, so per-run times are
  bimodal (~1.5x apart); the README reports the **minimum** over rounds (the run that landed on the fast cluster)
  and `bench/results/runtime.json` also has the medians. Median-based geomeans tell the same story: onepass 1.90x,
  onepass + guard 1.49x, Cranelift 1.21x, Liftoff 2.47x, Winch 3.21x native. An earlier full run under heavy
  background load (load average up to 78, `bench/results/runtime_run1.json`, medians of 5) gave onepass 1.80x,
  guard 1.59x, Cranelift 1.15x, Liftoff 2.73x, Winch 3.04x.
- Native code is built with `-ffp-contract=off` so its floating-point output is bit-identical to Wasm (no FMA
  contraction), and so that outputs can be compared. This also slightly slows native FP code.
- Workload sizes were chosen to run 0.1-0.5 s natively; startup is subtracted per engine, compile time is not
  (except for the precompiled wasmtime runs).



## Correctness

All of the following were run on the final build (Apple M5 Pro, macOS 27.0.1, Apple clang 21).

**Official spec test suite** (WebAssembly/spec `test/core` at commit `e308ca2`, the last revision before
multi-value and reference types; converted with wabt 1.0.42 `wast2json --disable-multi-value
--disable-reference-types --disable-bulk-memory --disable-simd`):

| engine | binary commands passed | skipped |
|---|---|---|
| interpreter | **19135 / 19135 (100%)** | 498 |
| JIT, explicit bounds checks | **19135 / 19135 (100%)** | 498 |
| JIT, guard pages | **19135 / 19135 (100%)** | 498 |

Every module, `assert_return`, `assert_trap`, `assert_exhaustion`, `assert_invalid`, `assert_malformed`,
`assert_unlinkable` and `assert_uninstantiable` command in binary form counts. The 498 skipped commands are
`assert_malformed`/`assert_invalid` cases given as **`.wat` text** (onepass has no text parser), so
`token.wast` and `utf8-invalid-encoding.wast` contribute nothing. Caveats: for rejected modules the runner checks
that decoding fails, not which of "malformed" vs "invalid" is reported; trap messages are matched by prefix.

<details><summary>Per-file results (74 files)</summary>

| file | interpreter | JIT | skipped (text format) |
|---|---|---|---|
| address | 242/242 | 242/242 | 1 |
| align | 110/110 | 110/110 | 46 |
| binary-leb128 | 81/81 | 81/81 | 0 |
| binary | 84/84 | 84/84 | 0 |
| block | 169/169 | 169/169 | 2 |
| br | 84/84 | 84/84 | 0 |
| br_if | 118/118 | 118/118 | 0 |
| br_table | 168/168 | 168/168 | 0 |
| break-drop | 4/4 | 4/4 | 0 |
| call | 83/83 | 83/83 | 0 |
| call_indirect | 141/141 | 141/141 | 11 |
| comments | 4/4 | 4/4 | 0 |
| const | 690/690 | 690/690 | 76 |
| conversions | 615/615 | 615/615 | 0 |
| custom | 10/10 | 10/10 | 0 |
| data | 45/45 | 45/45 | 0 |
| elem | 55/55 | 55/55 | 0 |
| endianness | 69/69 | 69/69 | 0 |
| exports | 82/82 | 82/82 | 0 |
| f32 | 2512/2512 | 2512/2512 | 0 |
| f32_bitwise | 364/364 | 364/364 | 0 |
| f32_cmp | 2407/2407 | 2407/2407 | 0 |
| f64 | 2512/2512 | 2512/2512 | 0 |
| f64_bitwise | 364/364 | 364/364 | 0 |
| f64_cmp | 2407/2407 | 2407/2407 | 0 |
| fac | 7/7 | 7/7 | 0 |
| float_exprs | 900/900 | 900/900 | 0 |
| float_literals | 85/85 | 85/85 | 76 |
| float_memory | 90/90 | 90/90 | 0 |
| float_misc | 441/441 | 441/441 | 0 |
| forward | 5/5 | 5/5 | 0 |
| func | 107/107 | 107/107 | 22 |
| func_ptrs | 36/36 | 36/36 | 0 |
| global | 78/78 | 78/78 | 3 |
| i32 | 458/458 | 458/458 | 0 |
| i64 | 414/414 | 414/414 | 0 |
| if | 141/141 | 141/141 | 10 |
| imports | 133/133 | 133/133 | 16 |
| inline-module | 1/1 | 1/1 | 0 |
| int_exprs | 108/108 | 108/108 | 0 |
| int_literals | 31/31 | 31/31 | 20 |
| labels | 29/29 | 29/29 | 0 |
| left-to-right | 96/96 | 96/96 | 0 |
| linking | 118/118 | 118/118 | 0 |
| load | 84/84 | 84/84 | 13 |
| local_get | 36/36 | 36/36 | 0 |
| local_set | 53/53 | 53/53 | 0 |
| local_tee | 97/97 | 97/97 | 0 |
| loop | 79/79 | 79/79 | 2 |
| memory | 73/73 | 73/73 | 6 |
| memory_grow | 94/94 | 94/94 | 0 |
| memory_redundancy | 8/8 | 8/8 | 0 |
| memory_size | 42/42 | 42/42 | 0 |
| memory_trap | 173/173 | 173/173 | 0 |
| names | 486/486 | 486/486 | 0 |
| nop | 88/88 | 88/88 | 0 |
| return | 84/84 | 84/84 | 0 |
| select | 111/111 | 111/111 | 0 |
| skip-stack-guard-page | 11/11 | 11/11 | 0 |
| stack | 5/5 | 5/5 | 0 |
| start | 19/19 | 19/19 | 1 |
| store | 61/61 | 61/61 | 7 |
| switch | 28/28 | 28/28 | 0 |
| table | 13/13 | 13/13 | 6 |
| token | 0/0 | 0/0 | 2 |
| traps | 36/36 | 36/36 | 0 |
| type | 3/3 | 3/3 | 2 |
| unreachable | 64/64 | 64/64 | 0 |
| unreached-invalid | 111/111 | 111/111 | 0 |
| unwind | 50/50 | 50/50 | 0 |
| utf8-custom-section-id | 176/176 | 176/176 | 0 |
| utf8-import-field | 176/176 | 176/176 | 0 |
| utf8-import-module | 176/176 | 176/176 | 0 |
| utf8-invalid-encoding | 0/0 | 0/0 | 176 |

</details>

**Differential fuzzing** (`tests/fuzz.c`). A typed random-module generator (arithmetic of all four types,
loads/stores near the memory end, `memory.grow`, blocks/loops/`br_table`, direct and indirect calls with
mismatching signatures, globals, all trapping operators) runs every export on the interpreter and the JIT and
compares results, traps, globals and the whole linear memory:

- 50,000 modules / 599,556 calls (184,463 of them trapping), explicit bounds checks: **0 mismatches**
- 20,000 modules / 239,640 calls (73,140 trapping), guard-page mode: **0 mismatches**
- `tests/mutation_check.sh` plants 6 realistic compiler bugs one at a time (wrong condition code, swapped
  `msub` operands, off-by-one bounds check, `load16_s` zero-extending, a lazy local read not detached on
  `local.set`, a lost immediate sign) — the fuzzer catches **6/6** within 5,000 modules.

**Encoder golden tests** (`tests/test_a64.sh`): 125 instruction forms, each emitted by `a64.h` and by
`clang -c` from the equivalent assembly, then compared through `otool -tv`: **125/125 identical**.

**Trap tests** (`tests/run_traps.sh`): 19 hand-written modules (out-of-bounds load at the memory edge,
33-bit effective address, access after `memory.grow`, empty memory, divide by zero, `INT_MIN / -1`,
`INT_MIN % -1` (must not trap), NaN/overflowing truncation, saturating truncation, null / out-of-range /
wrong-signature `call_indirect`, unbounded recursion with small and large frames, `proc_exit`) under the
interpreter, the JIT and the JIT with guard pages: **57/57**.

**Benchmark outputs.** Every workload's output (stdout+stderr minus timing lines) is compared against the native
build with `bench/check.sh`: onepass JIT, onepass guard-page mode and wasmtime match native on all 14 workloads
(PolyBench is checked with `-DPOLYBENCH_DUMP_ARRAYS` builds that print every output array). Native builds use
`-ffp-contract=off` so floating-point results are bit-identical.

## Limitations

- **Proposals:** Wasm 1.0 + sign-extension + non-trapping float-to-int only. No multi-value, reference types,
  bulk memory, SIMD, threads, tail calls, exceptions or memory64.
- **Relaxed decoding for wasi-libc.** The prebuilt wasi-libc in wasi-sdk 35 contains `memory.copy`/`memory.fill`
  and encodes the `call_indirect` reserved byte as a multi-byte LEB. The CLI therefore decodes in a "relaxed" mode
  that accepts exactly those two things (`memory.copy`/`fill` are implemented as calls into the runtime). The spec
  suite runs in strict mode.
- **No text format.** `.wat` modules in the spec suite are skipped (498 commands, see above).
- **WASI is a subset:** stdio, clocks, args/environ, `random_get`, `proc_exit`. No filesystem or sockets
  (everything else returns `ENOSYS`), and import signatures are trusted rather than checked.
- **Encoding limits in the single pass:** frames are limited to ~32 KB (`str` immediate range), conditional
  branches must stay within ±1 MB inside a function and calls within ±128 MB of code; exceeding these fails
  compilation with an error instead of falling back.
- **Codegen quality:** block boundaries flush the abstract stack to memory; a computed value that is immediately
  stored to a register-allocated local costs an extra `mov` (see the disassembly above); there is no
  load/store pair formation, no rematerialization and no inlining. Only 7 integer and 8 FP locals per function
  live in registers.
- **macOS/AArch64 only:** `MAP_JIT`, `pthread_jit_write_protect_np`, Darwin `ucontext` layout in the fault
  handler.
- **Not done from the original plan:** the copy-and-patch backend for comparison was not built, and no Lua
  workload (SQLite is the "real program"). V8 Liftoff code size is not reported (no stable way to extract it).
- **Measurement caveats:** see Methodology. The machine was shared with other heavy jobs during part of the runs.

## References

- A. Haas et al., *Bringing the Web up to Speed with WebAssembly*, PLDI 2017.
- C. Titzer, *Whose baseline compiler is it anyway?*, CGO 2024 (design space of Wasm baseline compilers).
- V8 team, *Liftoff: a new baseline compiler for WebAssembly in V8* (v8.dev blog, 2018).
- Bytecode Alliance, *Winch: WebAssembly Intentionally-Non-optimizing Compiler and Host* (wasmtime docs).
- H. Xu and F. Kjolstad, *Copy-and-Patch Compilation*, OOPSLA 2021.
- ARM, *Arm Architecture Reference Manual for A-profile architecture* (encodings used by `a64.h`).
- WebAssembly Core Specification 1.0; WASI `wasi_snapshot_preview1`.
- Benchmarks: EEMBC CoreMark, PolyBench/C 4.2.1 (L.-N. Pouchet), SQLite 3.55.0, Computer Language Benchmarks
  Game-style kernels (nbody, fannkuch, mandelbrot, spectral-norm, binary-trees) written for this repo.

## License

MIT, see `LICENSE`. Third-party benchmark sources are downloaded into `third_party/` (not committed) under their
own licenses.
