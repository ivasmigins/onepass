/* runtime.h - instances, memories, tables, traps, host functions. */
#ifndef ONEPASS_RUNTIME_H
#define ONEPASS_RUNTIME_H

#include "wasm.h"

enum Trap {
  TRAP_NONE = 0,
  TRAP_UNREACHABLE, TRAP_MEM_OOB, TRAP_DIV_ZERO, TRAP_INT_OVERFLOW,
  TRAP_INVALID_CONV, TRAP_UNDEF_ELEM, TRAP_UNINIT_ELEM, TRAP_SIG_MISMATCH,
  TRAP_STACK_OVERFLOW, TRAP_HOST, TRAP_EXIT, TRAP_COUNT
};
extern const char *trap_names[TRAP_COUNT];

enum Engine { ENGINE_INTERP = 0, ENGINE_JIT = 1 };

#define WASM_PAGE 65536ull
/* every memory reserves 8 GiB of address space (4 GiB + 4 GiB guard), so the
 * base never moves on memory.grow and guard-page mode needs no bounds checks */
#define MEM_RESERVE ((8ull << 30) + (64ull << 10))

typedef struct Memory {
  uint8_t *base;
  uint64_t size;       /* bytes, = pages * 64 KiB */
  uint32_t pages, max_pages;
  uint8_t has_max;
} Memory;

struct Instance;
typedef struct TableEntry {
  uint32_t sig;      /* canonical signature id (global), UINT32_MAX if null */
  uint32_t fidx;     /* function index within inst */
  void *code;        /* JIT entry (internal ABI) */
  struct Instance *inst;
  uint64_t pad;
} TableEntry;        /* 32 bytes */

typedef struct Table {
  TableEntry *entries;
  uint32_t size, max;
} Table;

typedef uint64_t (*HostFn)(struct Instance *caller, uint64_t *args, void *ctx);

typedef struct FuncRef {
  /* resolution of an imported function */
  HostFn host; void *host_ctx;          /* host function, or */
  struct Instance *inst; uint32_t fidx; /* function of another instance */
} FuncRef;

typedef struct Instance {
  /* ---- fields accessed by JIT code: keep offsets stable (see jit.c) ---- */
  uint8_t *mem_base;        /* 0 */
  Memory *mem;              /* 8 */
  TableEntry *table_base;   /* 16 */
  Table *table;             /* 24 */
  uint64_t stack_limit;     /* 32 */
  void *trap_fn;            /* 40: void (*)(Instance*, int) noreturn */
  void *grow_fn;            /* 48: uint32_t (*)(Instance*, uint32_t) */
  void *call_slow_fn;       /* 56: uint64_t (*)(Instance*, TableEntry*, uint64_t* args) */
  void *host_call_fn;       /* 64: uint64_t (*)(Instance*, uint32_t fidx, uint64_t* args) */
  void *memcpy_fn;          /* 72: memory.copy helper */
  void *memfill_fn;         /* 80: memory.fill helper */
  uint64_t **global_ptrs;   /* 88 */
  void **func_code;         /* 96: JIT code per function index */
  uint64_t pad0;            /* 104 */
  /* ---- not touched by JIT code ---- */
  Module *mod;
  int engine;
  FuncRef *imports;         /* per imported function */
  uint32_t *sig_ids;        /* module type idx -> global canonical sig id */
  struct JitCode *jit;
  Memory own_mem; Table own_table;
  void *user;               /* WASI state, etc. */
  uint64_t gvals[];         /* defined globals live inline (JIT: one load) */
} Instance;

/* external values for linking */
typedef struct ExternVal {
  uint8_t kind;
  FuncRef func; uint32_t func_sig; /* sig: global canonical id */
  Table *table;
  Memory *mem;
  uint64_t *global; uint8_t gtype, gmut;
} ExternVal;

typedef int (*ResolveFn)(void *ctx, const Import *im,
                         Instance *importer, uint32_t index, ExternVal *out);

/* global canonical signature ids (across modules) */
uint32_t rt_sig_id(const FuncType *t);
const FuncType *rt_sig_type(uint32_t id);

Instance *rt_instantiate(Module *m, int engine, ResolveFn resolve, void *rctx,
                         char *err, size_t errlen, int *trap_out);
void rt_free(Instance *inst);
int rt_find_export(Instance *inst, const char *name, uint32_t len, uint8_t kind, uint32_t *idx);
ExternVal rt_export(Instance *inst, uint32_t export_idx);

/* invoke a function. returns trap code (TRAP_NONE on success). args/result are 64-bit slots */
int rt_invoke(Instance *inst, uint32_t fidx, const uint64_t *args, uint64_t *result);

/* internal: call without trap barrier (must be inside rt_invoke) */
uint64_t rt_call(Instance *inst, uint32_t fidx, uint64_t *args);
__attribute__((noreturn)) void rt_trap(int code);
extern _Thread_local int rt_exit_code;
extern _Thread_local uint64_t rt_stack_limit; /* lowest allowed sp */

uint32_t rt_memory_grow(Instance *inst, uint32_t delta);
Memory *rt_memory_new(uint32_t pages, uint32_t max_pages, int has_max);
void rt_memory_free(Memory *m);

/* run fn(arg) on a fresh thread with a big stack (for deep recursion) */
void rt_run_on_big_stack(void (*fn)(void *), void *arg, size_t stack_bytes);

/* interpreter */
uint64_t interp_call(Instance *inst, uint32_t fidx, uint64_t *args);
void interp_reset_stack(void);

/* JIT */
typedef struct JitStats { double compile_ms; size_t code_bytes; size_t wasm_bytes; } JitStats;
int jit_compile(Instance *inst, char *err, size_t errlen);
uint64_t jit_call(Instance *inst, uint32_t fidx, uint64_t *args);
void jit_free(struct JitCode *jc);
extern int jit_guard_pages; /* 1: rely on guard pages instead of explicit bounds checks */
extern unsigned jit_flags;  /* JF_* optimization switches (for ablations) */
enum { JF_REGLOCALS = 1, JF_FUSE = 2, JF_IMM = 4, JF_ALL = 7 };
size_t jit_code_size(Instance *inst);
const uint8_t *jit_code_base(Instance *inst); /* start of the code buffer (jit_code_size bytes) */
size_t jit_func_code_size(Instance *inst); /* defined-function bodies only (no thunks/padding) */

#endif
