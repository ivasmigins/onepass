/* onepass: a single-pass WebAssembly JIT for AArch64.
 * wasm.h - module representation shared by decoder, interpreter and JIT. */
#ifndef ONEPASS_WASM_H
#define ONEPASS_WASM_H

#include <stdint.h>
#include <stddef.h>
#include <setjmp.h>

enum {
  T_I32 = 0x7F, T_I64 = 0x7E, T_F32 = 0x7D, T_F64 = 0x7C,
  T_FUNCREF = 0x70, T_VOID = 0x40, T_ANY = 0 /* validator: unknown */
};

enum { EXT_FUNC = 0, EXT_TABLE = 1, EXT_MEM = 2, EXT_GLOBAL = 3 };

static inline int is_float(uint8_t t) { return t == T_F32 || t == T_F64; }

typedef struct {
  uint32_t nparams;
  uint8_t *params;
  uint8_t nresults; /* 0 or 1 in Wasm 1.0 */
  uint8_t result;
  uint32_t canon;   /* canonical signature id: equal types share an id */
} FuncType;

typedef struct {
  uint8_t op;       /* 0x41..0x44 or 0x23 (global.get) */
  uint64_t val;
  uint32_t gidx;
} InitExpr;

typedef struct {
  uint32_t type_idx;
  uint8_t imported;
  /* defined functions */
  const uint8_t *code;   /* first instruction */
  const uint8_t *end;    /* one past final 'end' */
  uint32_t nlocals;      /* params + declared locals */
  uint8_t *local_types;
  uint32_t *local_uses;  /* weighted (by loop depth) use counts, from validation */
  uint32_t max_stack;    /* max operand stack height (values) */
  uint32_t max_ctl;      /* max control nesting */
  uint32_t max_out;      /* max stack-passed outgoing argument slots */
  uint8_t has_calls;
} Func;

typedef struct { uint8_t type, mut, imported; InitExpr init; } Global;
typedef struct { uint32_t min, max; uint8_t has_max; } Limits;

typedef struct {
  char *module, *name;
  uint32_t module_len, name_len;
  uint8_t kind;
  uint32_t idx; /* kind-specific index into module arrays (func idx, global idx) */
} Import;

typedef struct { char *name; uint32_t name_len; uint8_t kind; uint32_t idx; } Export;
typedef struct { InitExpr offset; uint32_t n; uint32_t *funcs; } ElemSeg;
typedef struct { InitExpr offset; uint32_t len; const uint8_t *bytes; } DataSeg;

typedef struct Module {
  const uint8_t *bytes; size_t len;
  FuncType *types; uint32_t ntypes;
  Import *imports; uint32_t nimports;
  Func *funcs; uint32_t nfuncs, nimported_funcs;
  Global *globals; uint32_t nglobals, nimported_globals;
  uint8_t has_table, table_imported; Limits table;
  uint8_t has_mem, mem_imported; Limits mem;
  Export *exports; uint32_t nexports;
  int64_t start; /* -1 if none */
  ElemSeg *elems; uint32_t nelems;
  DataSeg *datas; uint32_t ndatas;
  /* control side table for the interpreter, indexed by byte offset in module:
   * block/loop/if -> matching end (or else for if-with-else); else -> end */
  uint32_t *ctl_map;
  size_t code_bytes; /* total size of function bodies */
} Module;

/* decoder options */
typedef struct {
  int relaxed; /* accept LEB-encoded reserved bytes and memory.copy/fill (wasi-libc) */
} DecodeOpts;

/* Returns NULL on error and writes a message into err. kind_out = 1 malformed, 2 invalid */
Module *wasm_decode(const uint8_t *bytes, size_t len, const DecodeOpts *opts,
                    char *err, size_t errlen, int *kind_out);
void wasm_free(Module *m);

/* opcode signature table: operand/result types for simple numeric ops */
typedef struct { uint8_t a, b, r; } OpSig;
extern const OpSig op_sigs[256];
extern const OpSig fc_sigs[8];

#endif
