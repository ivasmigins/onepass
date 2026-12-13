# onepass

**A single-pass WebAssembly-to-AArch64 JIT in ~3,800 lines of dependency-free C11, with its own hand-written assembler.**

{{HEADLINE}}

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
make bench              # build workloads, check outputs, run all benchmarks (takes ~2 h on a loaded machine)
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

This is what the default configuration emits for a small summing loop (`scripts/disasm.sh`):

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

{{RESULTS}}
