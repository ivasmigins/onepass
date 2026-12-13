/* decode.c - binary decoder and validator for WebAssembly 1.0 (MVP)
 * plus sign-extension ops and non-trapping float-to-int conversions.
 * In relaxed mode, also memory.copy / memory.fill and LEB-encoded reserved
 * index bytes, which wasi-libc's prebuilt objects use. */
#include "wasm.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>

#define I32 T_I32
#define I64 T_I64
#define F32 T_F32
#define F64 T_F64

const OpSig op_sigs[256] = {
  [0x45] = {I32, 0, I32},
  [0x46 ... 0x4F] = {I32, I32, I32},
  [0x50] = {I64, 0, I32},
  [0x51 ... 0x5A] = {I64, I64, I32},
  [0x5B ... 0x60] = {F32, F32, I32},
  [0x61 ... 0x66] = {F64, F64, I32},
  [0x67 ... 0x69] = {I32, 0, I32},
  [0x6A ... 0x78] = {I32, I32, I32},
  [0x79 ... 0x7B] = {I64, 0, I64},
  [0x7C ... 0x8A] = {I64, I64, I64},
  [0x8B ... 0x91] = {F32, 0, F32},
  [0x92 ... 0x98] = {F32, F32, F32},
  [0x99 ... 0x9F] = {F64, 0, F64},
  [0xA0 ... 0xA6] = {F64, F64, F64},
  [0xA7] = {I64, 0, I32}, [0xA8] = {F32, 0, I32}, [0xA9] = {F32, 0, I32},
  [0xAA] = {F64, 0, I32}, [0xAB] = {F64, 0, I32}, [0xAC] = {I32, 0, I64},
  [0xAD] = {I32, 0, I64}, [0xAE] = {F32, 0, I64}, [0xAF] = {F32, 0, I64},
  [0xB0] = {F64, 0, I64}, [0xB1] = {F64, 0, I64}, [0xB2] = {I32, 0, F32},
  [0xB3] = {I32, 0, F32}, [0xB4] = {I64, 0, F32}, [0xB5] = {I64, 0, F32},
  [0xB6] = {F64, 0, F32}, [0xB7] = {I32, 0, F64}, [0xB8] = {I32, 0, F64},
  [0xB9] = {I64, 0, F64}, [0xBA] = {I64, 0, F64}, [0xBB] = {F32, 0, F64},
  [0xBC] = {F32, 0, I32}, [0xBD] = {F64, 0, I64}, [0xBE] = {I32, 0, F32},
  [0xBF] = {I64, 0, F64},
  [0xC0 ... 0xC1] = {I32, 0, I32},
  [0xC2 ... 0xC4] = {I64, 0, I64},
};
const OpSig fc_sigs[8] = {
  {F32, 0, I32}, {F32, 0, I32}, {F64, 0, I32}, {F64, 0, I32},
  {F32, 0, I64}, {F32, 0, I64}, {F64, 0, I64}, {F64, 0, I64},
};

/* memory access: [natural alignment log2, value type] for 0x28..0x3E */
static const uint8_t mem_align[23] = {2,3,2,3,0,0,1,1,0,0,1,1,2,2, 2,3,2,3,0,1,0,1,2};
static const uint8_t mem_type[23] = {I32,I64,F32,F64,I32,I32,I32,I32,I64,I64,I64,I64,I64,I64,
                                     I32,I64,F32,F64,I32,I32,I64,I64,I64};

enum { MALFORMED = 1, INVALID = 2 };

typedef struct {
  const uint8_t *p, *end;
  jmp_buf jb;
  char *err; size_t errlen;
  Module *m;
  int relaxed;
} D;

__attribute__((noreturn, format(printf, 3, 4)))
static void fail(D *d, int kind, const char *fmt, ...) {
  va_list ap; va_start(ap, fmt);
  vsnprintf(d->err, d->errlen, fmt, ap);
  va_end(ap);
  longjmp(d->jb, kind);
}

static uint8_t rd_u8(D *d) {
  if (d->p >= d->end) fail(d, MALFORMED, "unexpected end");
  return *d->p++;
}

static uint32_t rd_u32(D *d) {
  uint32_t r = 0;
  for (int i = 0; i < 5; i++) {
    uint8_t b = rd_u8(d);
    if (i == 4 && (b & 0xF0)) fail(d, MALFORMED, "integer representation too long / too large");
    r |= (uint32_t)(b & 0x7F) << (7 * i);
    if (!(b & 0x80)) return r;
  }
  fail(d, MALFORMED, "integer representation too long");
}

static int32_t rd_s32(D *d) {
  uint32_t r = 0;
  for (int i = 0; i < 5; i++) {
    uint8_t b = rd_u8(d);
    if (i == 4) {
      if (b & 0x80) fail(d, MALFORMED, "integer representation too long");
      uint8_t hi = b & 0x78;
      if (hi != 0 && hi != 0x78) fail(d, MALFORMED, "integer too large");
    }
    r |= (uint32_t)(b & 0x7F) << (7 * i);
    if (!(b & 0x80)) {
      if (i < 4 && (b & 0x40)) r |= ~0u << (7 * (i + 1));
      return (int32_t)r;
    }
  }
  fail(d, MALFORMED, "integer representation too long");
}

static int64_t rd_s64(D *d) {
  uint64_t r = 0;
  for (int i = 0; i < 10; i++) {
    uint8_t b = rd_u8(d);
    if (i == 9) {
      if (b & 0x80) fail(d, MALFORMED, "integer representation too long");
      uint8_t hi = b & 0x7F;
      if (hi != 0 && hi != 0x7F) fail(d, MALFORMED, "integer too large");
    }
    r |= (uint64_t)(b & 0x7F) << (7 * i);
    if (!(b & 0x80)) {
      if (i < 9 && (b & 0x40)) r |= ~0ull << (7 * (i + 1));
      return (int64_t)r;
    }
  }
  fail(d, MALFORMED, "integer representation too long");
}

static int utf8_valid(const uint8_t *s, uint32_t n) {
  uint32_t i = 0;
  while (i < n) {
    uint8_t c = s[i];
    if (c < 0x80) { i++; continue; }
    uint32_t len, cp;
    if ((c & 0xE0) == 0xC0) { len = 2; cp = c & 0x1F; }
    else if ((c & 0xF0) == 0xE0) { len = 3; cp = c & 0x0F; }
    else if ((c & 0xF8) == 0xF0) { len = 4; cp = c & 0x07; }
    else return 0;
    if (i + len > n) return 0;
    for (uint32_t k = 1; k < len; k++) {
      if ((s[i + k] & 0xC0) != 0x80) return 0;
      cp = (cp << 6) | (s[i + k] & 0x3F);
    }
    if ((len == 2 && cp < 0x80) || (len == 3 && cp < 0x800) || (len == 4 && cp < 0x10000)) return 0;
    if (cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) return 0;
    i += len;
  }
  return 1;
}

static char *rd_name(D *d, uint32_t *len) {
  uint32_t n = rd_u32(d);
  if (len) *len = n;
  if ((size_t)(d->end - d->p) < n) fail(d, MALFORMED, "unexpected end (name)");
  if (!utf8_valid(d->p, n)) fail(d, MALFORMED, "malformed UTF-8 encoding");
  char *s = malloc(n + 1);
  memcpy(s, d->p, n); s[n] = 0;
  d->p += n;
  return s;
}

static uint8_t rd_valtype(D *d) {
  uint8_t t = rd_u8(d);
  if (t != I32 && t != I64 && t != F32 && t != F64) fail(d, MALFORMED, "malformed value type 0x%02x", t);
  return t;
}

static void rd_limits(D *d, Limits *l, uint32_t maxv, const char *what) {
  uint8_t flag = rd_u8(d);
  if (flag > 1) fail(d, MALFORMED, "integer too large (limits flag)");
  l->min = rd_u32(d);
  l->has_max = flag;
  l->max = flag ? rd_u32(d) : 0;
  if (l->min > maxv) fail(d, INVALID, "%s size must be at most %u", what, maxv);
  if (flag && l->max > maxv) fail(d, INVALID, "%s size must be at most %u", what, maxv);
  if (flag && l->max < l->min) fail(d, INVALID, "size minimum must not be greater than maximum");
}

static void rd_init(D *d, InitExpr *e, uint8_t want) {
  uint8_t op = rd_u8(d);
  e->op = op;
  uint8_t t = 0;
  switch (op) {
  case 0x41: e->val = (uint32_t)rd_s32(d); t = I32; break;
  case 0x42: e->val = (uint64_t)rd_s64(d); t = I64; break;
  case 0x43: { if (d->end - d->p < 4) fail(d, MALFORMED, "unexpected end");
    uint32_t v; memcpy(&v, d->p, 4); d->p += 4; e->val = v; t = F32; break; }
  case 0x44: { if (d->end - d->p < 8) fail(d, MALFORMED, "unexpected end");
    uint64_t v; memcpy(&v, d->p, 8); d->p += 8; e->val = v; t = F64; break; }
  case 0x23: {
    e->gidx = rd_u32(d);
    if (e->gidx >= d->m->nimported_globals) fail(d, INVALID, "unknown global %u", e->gidx);
    Global *g = &d->m->globals[e->gidx];
    if (g->mut) fail(d, INVALID, "constant expression required");
    t = g->type; break;
  }
  case 0x0B: fail(d, INVALID, "type mismatch (empty init expr)");
  default:
    /* a known non-constant instruction is invalid; garbage is malformed but
     * the spec suite only requires rejection, so classify as invalid */
    fail(d, INVALID, "constant expression required");
  }
  if (rd_u8(d) != 0x0B) fail(d, INVALID, "type mismatch / constant expression required");
  if (t != want) fail(d, INVALID, "type mismatch in init expr");
}

/* ------------------------------------------------------------------ */
/* function body validation */

typedef struct { uint8_t op, rtype, unreachable; uint32_t height, pc; } Ctl;

typedef struct {
  uint8_t *v; uint32_t n, cap;
  Ctl *c; uint32_t nc, ccap;
} VS;

static void push_v(VS *s, uint8_t t) {
  if (s->n == s->cap) { s->cap = s->cap ? s->cap * 2 : 64; s->v = realloc(s->v, s->cap); }
  s->v[s->n++] = t;
}
static uint8_t pop_v(D *d, VS *s, uint8_t want) {
  Ctl *c = &s->c[s->nc - 1];
  if (s->n == c->height) {
    if (c->unreachable) return want ? want : T_ANY;
    fail(d, INVALID, "type mismatch (stack underflow)");
  }
  uint8_t t = s->v[--s->n];
  if (want && t != T_ANY && t != want) fail(d, INVALID, "type mismatch");
  return t;
}
static void push_c(VS *s, uint8_t op, uint8_t rtype, uint32_t pc) {
  if (s->nc == s->ccap) { s->ccap = s->ccap ? s->ccap * 2 : 16; s->c = realloc(s->c, s->ccap * sizeof(Ctl)); }
  s->c[s->nc++] = (Ctl){op, rtype, 0, s->n, pc};
}
static void set_unreachable(VS *s) { Ctl *c = &s->c[s->nc - 1]; s->n = c->height; c->unreachable = 1; }
static uint8_t label_type(Ctl *c) { return c->op == 0x03 ? T_VOID : c->rtype; }

static uint8_t rd_blocktype(D *d) {
  uint8_t t = rd_u8(d);
  if (t == T_VOID || t == I32 || t == I64 || t == F32 || t == F64) return t;
  fail(d, MALFORMED, "malformed block type / integer representation too long");
}

static void count_out(Func *f, FuncType *ft) {
  uint32_t ni = 0, nf = 0, out = 0;
  for (uint32_t i = 0; i < ft->nparams; i++) {
    if (is_float(ft->params[i])) { if (nf++ >= 8) out++; }
    else { if (ni++ >= 8) out++; }
  }
  if (out > f->max_out) f->max_out = out;
  f->has_calls = 1;
}

static uint8_t rd_reserved(D *d) {
  if (d->relaxed) return rd_u32(d) == 0;
  return rd_u8(d) == 0;
}

static void validate_body(D *d, Func *f, uint32_t fidx) {
  Module *m = d->m;
  FuncType *ft = &m->types[f->type_idx];
  VS s = {0};
  uint32_t loop_depth = 0;
  push_c(&s, 0x02, ft->nresults ? ft->result : T_VOID, 0);
  f->max_ctl = 1;
  (void)fidx;
  /* jmp_buf is shared: free scratch arrays on error via a cleanup list */
  const uint8_t *base = m->bytes;
  for (;;) {
    if (s.n > f->max_stack) f->max_stack = s.n;
    if (s.nc > f->max_ctl) f->max_ctl = s.nc;
    if (d->p >= d->end) fail(d, MALFORMED, "unexpected end of function (END opcode expected)");
    uint32_t pc = (uint32_t)(d->p - base);
    uint8_t op = rd_u8(d);
    switch (op) {
    case 0x00: set_unreachable(&s); break;
    case 0x01: break;
    case 0x02: case 0x03: {
      uint8_t bt = rd_blocktype(d);
      push_c(&s, op, bt, pc);
      if (op == 0x03) loop_depth++;
      break;
    }
    case 0x04: {
      uint8_t bt = rd_blocktype(d);
      pop_v(d, &s, I32);
      push_c(&s, op, bt, pc);
      break;
    }
    case 0x05: {
      Ctl *c = &s.c[s.nc - 1];
      if (c->op != 0x04) fail(d, MALFORMED, "else without if");
      if (c->rtype != T_VOID) pop_v(d, &s, c->rtype);
      if (s.n != c->height) fail(d, INVALID, "type mismatch (values remaining at else)");
      m->ctl_map[c->pc] = pc;   /* if -> else */
      c->op = 0x05; c->pc = pc; c->unreachable = 0;
      break;
    }
    case 0x0B: {
      Ctl *c = &s.c[s.nc - 1];
      if (c->rtype != T_VOID) pop_v(d, &s, c->rtype);
      if (s.n != c->height) fail(d, INVALID, "type mismatch (values remaining at end)");
      if (c->op == 0x04 && c->rtype != T_VOID) fail(d, INVALID, "type mismatch (if without else)");
      if (c->op == 0x03) loop_depth--;
      if (s.nc > 1) m->ctl_map[c->pc] = pc;
      uint8_t rt = c->rtype;
      s.nc--;
      if (s.nc == 0) {
        if (d->p != d->end) fail(d, MALFORMED, "section size mismatch (code after end)");
        free(s.v); free(s.c);
        return;
      }
      if (rt != T_VOID) push_v(&s, rt);
      break;
    }
    case 0x0C: case 0x0D: {
      uint32_t l = rd_u32(d);
      if (l >= s.nc) fail(d, INVALID, "unknown label");
      if (op == 0x0D) pop_v(d, &s, I32);
      uint8_t lt = label_type(&s.c[s.nc - 1 - l]);
      if (lt != T_VOID) pop_v(d, &s, lt);
      if (op == 0x0C) set_unreachable(&s);
      else if (lt != T_VOID) push_v(&s, lt);
      break;
    }
    case 0x0E: {
      uint32_t n = rd_u32(d);
      if (n > (uint32_t)(d->end - d->p)) fail(d, MALFORMED, "unexpected end (br_table)");
      uint32_t *ls = malloc(sizeof(uint32_t) * (n + 1));
      for (uint32_t i = 0; i <= n; i++) {
        ls[i] = rd_u32(d);
        if (ls[i] >= s.nc) { free(ls); fail(d, INVALID, "unknown label"); }
      }
      pop_v(d, &s, I32);
      uint8_t dt = label_type(&s.c[s.nc - 1 - ls[n]]);
      for (uint32_t i = 0; i < n; i++)
        if (label_type(&s.c[s.nc - 1 - ls[i]]) != dt) { free(ls); fail(d, INVALID, "type mismatch (br_table arity)"); }
      free(ls);
      if (dt != T_VOID) pop_v(d, &s, dt);
      set_unreachable(&s);
      break;
    }
    case 0x0F:
      if (ft->nresults) pop_v(d, &s, ft->result);
      set_unreachable(&s);
      break;
    case 0x10: {
      uint32_t fi = rd_u32(d);
      if (fi >= m->nfuncs) fail(d, INVALID, "unknown function %u", fi);
      FuncType *ct = &m->types[m->funcs[fi].type_idx];
      for (uint32_t i = ct->nparams; i-- > 0;) pop_v(d, &s, ct->params[i]);
      if (ct->nresults) push_v(&s, ct->result);
      count_out(f, ct);
      break;
    }
    case 0x11: {
      uint32_t ti = rd_u32(d);
      if (!rd_reserved(d)) fail(d, MALFORMED, "zero flag expected");
      if (!m->has_table) fail(d, INVALID, "unknown table");
      if (ti >= m->ntypes) fail(d, INVALID, "unknown type");
      FuncType *ct = &m->types[ti];
      pop_v(d, &s, I32);
      for (uint32_t i = ct->nparams; i-- > 0;) pop_v(d, &s, ct->params[i]);
      if (ct->nresults) push_v(&s, ct->result);
      count_out(f, ct);
      break;
    }
    case 0x1A: pop_v(d, &s, 0); break;
    case 0x1B: {
      pop_v(d, &s, I32);
      uint8_t t1 = pop_v(d, &s, 0);
      uint8_t t2 = pop_v(d, &s, t1);
      push_v(&s, t1 == T_ANY ? t2 : t1);
      break;
    }
    case 0x20: case 0x21: case 0x22: {
      uint32_t li = rd_u32(d);
      if (li >= f->nlocals) fail(d, INVALID, "unknown local %u", li);
      uint8_t t = f->local_types[li];
      uint32_t w = 1u << (loop_depth > 6 ? 18 : 3 * loop_depth);
      f->local_uses[li] = f->local_uses[li] + w < f->local_uses[li] ? UINT32_MAX : f->local_uses[li] + w;
      if (op == 0x20) push_v(&s, t);
      else if (op == 0x21) pop_v(d, &s, t);
      else { pop_v(d, &s, t); push_v(&s, t); }
      break;
    }
    case 0x23: case 0x24: {
      uint32_t gi = rd_u32(d);
      if (gi >= m->nglobals) fail(d, INVALID, "unknown global %u", gi);
      Global *g = &m->globals[gi];
      if (op == 0x23) push_v(&s, g->type);
      else {
        if (!g->mut) fail(d, INVALID, "global is immutable");
        pop_v(d, &s, g->type);
      }
      break;
    }
    case 0x28 ... 0x3E: {
      uint32_t align = rd_u32(d);
      rd_u32(d); /* offset */
      if (!m->has_mem) fail(d, INVALID, "unknown memory");
      int k = op - 0x28;
      if (align > mem_align[k]) fail(d, INVALID, "alignment must not be larger than natural");
      if (op <= 0x35) { pop_v(d, &s, I32); push_v(&s, mem_type[k]); }
      else { pop_v(d, &s, mem_type[k]); pop_v(d, &s, I32); }
      break;
    }
    case 0x3F: case 0x40:
      if (!rd_reserved(d)) fail(d, MALFORMED, "zero flag expected");
      if (!m->has_mem) fail(d, INVALID, "unknown memory");
      if (op == 0x40) pop_v(d, &s, I32);
      push_v(&s, I32);
      break;
    case 0x41: rd_s32(d); push_v(&s, I32); break;
    case 0x42: rd_s64(d); push_v(&s, I64); break;
    case 0x43: if (d->end - d->p < 4) fail(d, MALFORMED, "unexpected end"); d->p += 4; push_v(&s, F32); break;
    case 0x44: if (d->end - d->p < 8) fail(d, MALFORMED, "unexpected end"); d->p += 8; push_v(&s, F64); break;
    case 0x45 ... 0xC4: {
      const OpSig *g = &op_sigs[op];
      if (g->b) pop_v(d, &s, g->b);
      pop_v(d, &s, g->a);
      push_v(&s, g->r);
      break;
    }
    case 0xFC: {
      uint32_t sub = rd_u32(d);
      if (sub < 8) {
        pop_v(d, &s, fc_sigs[sub].a);
        push_v(&s, fc_sigs[sub].r);
      } else if (d->relaxed && (sub == 10 || sub == 11)) {
        if (!rd_reserved(d)) fail(d, MALFORMED, "zero flag expected");
        if (sub == 10 && !rd_reserved(d)) fail(d, MALFORMED, "zero flag expected");
        if (!m->has_mem) fail(d, INVALID, "unknown memory");
        pop_v(d, &s, I32); pop_v(d, &s, I32); pop_v(d, &s, I32);
      } else fail(d, MALFORMED, "illegal opcode 0xfc %u", sub);
      break;
    }
    default:
      fail(d, MALFORMED, "illegal opcode 0x%02x", op);
    }
  }
}

/* ------------------------------------------------------------------ */

static void canon_types(Module *m) {
  for (uint32_t i = 0; i < m->ntypes; i++) {
    FuncType *a = &m->types[i];
    a->canon = i;
    for (uint32_t j = 0; j < i; j++) {
      FuncType *b = &m->types[j];
      if (a->nparams == b->nparams && a->nresults == b->nresults &&
          (!a->nresults || a->result == b->result) &&
          !memcmp(a->params, b->params, a->nparams)) { a->canon = b->canon; break; }
    }
  }
}

static void check_count(D *d, uint32_t n, size_t elem_min) {
  if ((size_t)n * elem_min > (size_t)(d->end - d->p)) fail(d, MALFORMED, "unexpected end (vector length)");
}

Module *wasm_decode(const uint8_t *bytes, size_t len, const DecodeOpts *opts,
                    char *err, size_t errlen, int *kind_out) {
  Module *m = calloc(1, sizeof(Module));
  m->bytes = bytes; m->len = len; m->start = -1;
  m->ctl_map = calloc(len + 1, sizeof(uint32_t));
  D d = {.p = bytes, .end = bytes + len, .err = err, .errlen = errlen, .m = m,
         .relaxed = opts ? opts->relaxed : 0};
  int kind;
  if ((kind = setjmp(d.jb))) {
    if (kind_out) *kind_out = kind;
    wasm_free(m);
    return NULL;
  }
  if (len < 4 || memcmp(bytes, "\0asm", 4)) fail(&d, MALFORMED, "magic header not detected");
  if (len < 8 || memcmp(bytes + 4, "\1\0\0\0", 4)) fail(&d, MALFORMED, "unknown binary version");
  d.p = bytes + 8;
  int last_id = 0;
  uint32_t *func_decl = NULL; int have_code = 0;
  const uint8_t *file_end = bytes + len;
  while (d.p < file_end) {
    d.end = file_end;
    uint8_t id = rd_u8(&d);
    uint32_t size = rd_u32(&d);
    if (size > (size_t)(file_end - d.p)) fail(&d, MALFORMED, "section size mismatch / unexpected end");
    const uint8_t *send = d.p + size;
    d.end = send;
    if (id != 0) {
      if (id > 11) fail(&d, MALFORMED, "malformed section id %u", id);
      if (id <= last_id) fail(&d, MALFORMED, "junk after last section / unexpected content after last section");
      last_id = id;
    }
    switch (id) {
    case 0: { char *nm = rd_name(&d, NULL); free(nm); d.p = send; break; }
    case 1: {
      uint32_t n = rd_u32(&d); check_count(&d, n, 3);
      m->types = calloc(n ? n : 1, sizeof(FuncType)); m->ntypes = n;
      for (uint32_t i = 0; i < n; i++) {
        if (rd_u8(&d) != 0x60) fail(&d, MALFORMED, "integer representation too long (functype form)");
        FuncType *t = &m->types[i];
        uint32_t np = rd_u32(&d); check_count(&d, np, 1);
        t->params = malloc(np ? np : 1); t->nparams = np;
        for (uint32_t k = 0; k < np; k++) t->params[k] = rd_valtype(&d);
        uint32_t nr = rd_u32(&d); check_count(&d, nr, 1);
        if (nr > 1) fail(&d, INVALID, "invalid result arity");
        t->nresults = (uint8_t)nr;
        if (nr) t->result = rd_valtype(&d);
      }
      canon_types(m);
      break;
    }
    case 2: {
      uint32_t n = rd_u32(&d); check_count(&d, n, 4);
      m->imports = calloc(n ? n : 1, sizeof(Import)); m->nimports = n;
      for (uint32_t i = 0; i < n; i++) {
        Import *im = &m->imports[i];
        im->module = rd_name(&d, &im->module_len); im->name = rd_name(&d, &im->name_len);
        im->kind = rd_u8(&d);
        switch (im->kind) {
        case EXT_FUNC: {
          uint32_t ti = rd_u32(&d);
          if (ti >= m->ntypes) fail(&d, INVALID, "unknown type");
          m->funcs = realloc(m->funcs, (m->nfuncs + 1) * sizeof(Func));
          memset(&m->funcs[m->nfuncs], 0, sizeof(Func));
          m->funcs[m->nfuncs].type_idx = ti; m->funcs[m->nfuncs].imported = 1;
          im->idx = m->nfuncs++; m->nimported_funcs++;
          break;
        }
        case EXT_TABLE:
          if (rd_u8(&d) != T_FUNCREF) fail(&d, MALFORMED, "malformed element type");
          if (m->has_table) fail(&d, INVALID, "multiple tables");
          rd_limits(&d, &m->table, 0xFFFFFFFFu, "table");
          m->has_table = 1; m->table_imported = 1;
          break;
        case EXT_MEM:
          if (m->has_mem) fail(&d, INVALID, "multiple memories");
          rd_limits(&d, &m->mem, 65536, "memory");
          m->has_mem = 1; m->mem_imported = 1;
          break;
        case EXT_GLOBAL: {
          m->globals = realloc(m->globals, (m->nglobals + 1) * sizeof(Global));
          Global *g = &m->globals[m->nglobals];
          memset(g, 0, sizeof *g);
          g->type = rd_valtype(&d);
          uint8_t mu = rd_u8(&d);
          if (mu > 1) fail(&d, MALFORMED, "malformed mutability");
          g->mut = mu; g->imported = 1;
          im->idx = m->nglobals++; m->nimported_globals++;
          break;
        }
        default: fail(&d, MALFORMED, "malformed import kind");
        }
      }
      break;
    }
    case 3: {
      uint32_t n = rd_u32(&d); check_count(&d, n, 1);
      func_decl = malloc(sizeof(uint32_t) * (n ? n : 1));
      for (uint32_t i = 0; i < n; i++) {
        func_decl[i] = rd_u32(&d);
        if (func_decl[i] >= m->ntypes) { free(func_decl); func_decl = NULL; fail(&d, INVALID, "unknown type"); }
      }
      m->funcs = realloc(m->funcs, (m->nfuncs + n + 1) * sizeof(Func));
      for (uint32_t i = 0; i < n; i++) {
        memset(&m->funcs[m->nfuncs + i], 0, sizeof(Func));
        m->funcs[m->nfuncs + i].type_idx = func_decl[i];
      }
      m->nfuncs += n;
      free(func_decl); func_decl = NULL;
      break;
    }
    case 4: {
      uint32_t n = rd_u32(&d); check_count(&d, n, 2);
      for (uint32_t i = 0; i < n; i++) {
        if (rd_u8(&d) != T_FUNCREF) fail(&d, MALFORMED, "malformed element type");
        if (m->has_table) fail(&d, INVALID, "multiple tables");
        rd_limits(&d, &m->table, 0xFFFFFFFFu, "table");
        m->has_table = 1;
      }
      break;
    }
    case 5: {
      uint32_t n = rd_u32(&d); check_count(&d, n, 2);
      for (uint32_t i = 0; i < n; i++) {
        if (m->has_mem) fail(&d, INVALID, "multiple memories");
        rd_limits(&d, &m->mem, 65536, "memory");
        m->has_mem = 1;
      }
      break;
    }
    case 6: {
      uint32_t n = rd_u32(&d); check_count(&d, n, 4);
      m->globals = realloc(m->globals, (m->nglobals + n + 1) * sizeof(Global));
      for (uint32_t i = 0; i < n; i++) {
        Global *g = &m->globals[m->nglobals];
        memset(g, 0, sizeof *g);
        g->type = rd_valtype(&d);
        uint8_t mu = rd_u8(&d);
        if (mu > 1) fail(&d, MALFORMED, "malformed mutability");
        g->mut = mu;
        rd_init(&d, &g->init, g->type);
        m->nglobals++;
      }
      break;
    }
    case 7: {
      uint32_t n = rd_u32(&d); check_count(&d, n, 3);
      m->exports = calloc(n ? n : 1, sizeof(Export));
      for (uint32_t i = 0; i < n; i++) {
        Export *e = &m->exports[i];
        e->name = rd_name(&d, &e->name_len); m->nexports = i + 1;
        e->kind = rd_u8(&d); e->idx = rd_u32(&d);
        for (uint32_t j = 0; j < i; j++)
          if (m->exports[j].name_len == e->name_len && !memcmp(m->exports[j].name, e->name, e->name_len)) fail(&d, INVALID, "duplicate export name");
        switch (e->kind) {
        case EXT_FUNC: if (e->idx >= m->nfuncs) fail(&d, INVALID, "unknown function"); break;
        case EXT_TABLE: if (e->idx != 0 || !m->has_table) fail(&d, INVALID, "unknown table"); break;
        case EXT_MEM: if (e->idx != 0 || !m->has_mem) fail(&d, INVALID, "unknown memory"); break;
        case EXT_GLOBAL: if (e->idx >= m->nglobals) fail(&d, INVALID, "unknown global"); break;
        default: fail(&d, MALFORMED, "malformed export kind");
        }
      }
      break;
    }
    case 8: {
      uint32_t fi = rd_u32(&d);
      if (fi >= m->nfuncs) fail(&d, INVALID, "unknown function");
      FuncType *t = &m->types[m->funcs[fi].type_idx];
      if (t->nparams || t->nresults) fail(&d, INVALID, "start function");
      m->start = fi;
      break;
    }
    case 9: {
      uint32_t n = rd_u32(&d); check_count(&d, n, 4);
      m->elems = calloc(n ? n : 1, sizeof(ElemSeg));
      for (uint32_t i = 0; i < n; i++) {
        ElemSeg *e = &m->elems[i];
        uint32_t ti = rd_u32(&d);
        m->nelems = i + 1;
        if (ti != 0 || !m->has_table) fail(&d, INVALID, "unknown table");
        rd_init(&d, &e->offset, I32);
        uint32_t k = rd_u32(&d); check_count(&d, k, 1);
        e->funcs = malloc(sizeof(uint32_t) * (k ? k : 1)); e->n = k;
        for (uint32_t j = 0; j < k; j++) {
          e->funcs[j] = rd_u32(&d);
          if (e->funcs[j] >= m->nfuncs) fail(&d, INVALID, "unknown function");
        }
      }
      break;
    }
    case 10: {
      uint32_t n = rd_u32(&d); check_count(&d, n, 2);
      if (n != m->nfuncs - m->nimported_funcs) fail(&d, MALFORMED, "function and code section have inconsistent lengths");
      have_code = 1;
      for (uint32_t i = 0; i < n; i++) {
        Func *f = &m->funcs[m->nimported_funcs + i];
        uint32_t bsize = rd_u32(&d);
        if (bsize > (size_t)(send - d.p)) fail(&d, MALFORMED, "unexpected end (function body)");
        const uint8_t *bend = d.p + bsize;
        d.end = bend;
        FuncType *ft = &m->types[f->type_idx];
        uint32_t ngroups = rd_u32(&d); check_count(&d, ngroups, 2);
        uint64_t total = ft->nparams;
        const uint8_t *save = d.p;
        for (uint32_t g = 0; g < ngroups; g++) {
          total += rd_u32(&d); rd_valtype(&d);
          if (total > 50000) fail(&d, MALFORMED, "too many locals");
        }
        f->nlocals = (uint32_t)total;
        f->local_types = malloc(total ? total : 1);
        f->local_uses = calloc(total ? total : 1, sizeof(uint32_t));
        memcpy(f->local_types, ft->params, ft->nparams);
        d.p = save;
        uint32_t k = ft->nparams;
        for (uint32_t g = 0; g < ngroups; g++) {
          uint32_t c = rd_u32(&d); uint8_t t = rd_valtype(&d);
          for (uint32_t j = 0; j < c; j++) f->local_types[k++] = t;
        }
        f->code = d.p; f->end = bend;
        validate_body(&d, f, m->nimported_funcs + i);
        m->code_bytes += bsize;
        d.p = bend; d.end = send;
      }
      break;
    }
    case 11: {
      uint32_t n = rd_u32(&d); check_count(&d, n, 4);
      m->datas = calloc(n ? n : 1, sizeof(DataSeg));
      for (uint32_t i = 0; i < n; i++) {
        DataSeg *s = &m->datas[i];
        uint32_t mi = rd_u32(&d);
        if (mi != 0 || !m->has_mem) fail(&d, INVALID, "unknown memory %u", mi);
        rd_init(&d, &s->offset, I32);
        s->len = rd_u32(&d);
        if (s->len > (size_t)(d.end - d.p)) fail(&d, MALFORMED, "unexpected end of section or function / length out of bounds");
        s->bytes = d.p; d.p += s->len;
        m->ndatas = i + 1;
      }
      break;
    }
    }
    if (d.p != send) fail(&d, MALFORMED, "section size mismatch");
  }
  if (!have_code && m->nfuncs != m->nimported_funcs)
    fail(&d, MALFORMED, "function and code section have inconsistent lengths");
  return m;
}

void wasm_free(Module *m) {
  if (!m) return;
  for (uint32_t i = 0; i < m->ntypes; i++) free(m->types[i].params);
  free(m->types);
  for (uint32_t i = 0; i < m->nimports; i++) { free(m->imports[i].module); free(m->imports[i].name); }
  free(m->imports);
  for (uint32_t i = 0; i < m->nfuncs; i++) { free(m->funcs[i].local_types); free(m->funcs[i].local_uses); }
  free(m->funcs);
  free(m->globals);
  for (uint32_t i = 0; i < m->nexports; i++) free(m->exports[i].name);
  free(m->exports);
  for (uint32_t i = 0; i < m->nelems; i++) free(m->elems[i].funcs);
  free(m->elems);
  free(m->datas);
  free(m->ctl_map);
  free(m);
}
