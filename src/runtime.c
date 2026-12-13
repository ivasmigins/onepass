/* runtime.c - instantiation, linking, traps, memories, tables. */
#include "runtime.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <sys/mman.h>

const char *trap_names[TRAP_COUNT] = {
  "", "unreachable", "out of bounds memory access", "integer divide by zero",
  "integer overflow", "invalid conversion to integer", "undefined element",
  "uninitialized element", "indirect call type mismatch", "call stack exhausted",
  "host error", "exit",
};

/* ---------------- canonical signatures (process-wide) ---------------- */
static FuncType *g_sigs; static uint32_t g_nsigs, g_capsigs;
static pthread_mutex_t g_sig_lock = PTHREAD_MUTEX_INITIALIZER;

uint32_t rt_sig_id(const FuncType *t) {
  pthread_mutex_lock(&g_sig_lock);
  for (uint32_t i = 0; i < g_nsigs; i++) {
    FuncType *s = &g_sigs[i];
    if (s->nparams == t->nparams && s->nresults == t->nresults &&
        (!s->nresults || s->result == t->result) && !memcmp(s->params, t->params, t->nparams)) {
      pthread_mutex_unlock(&g_sig_lock);
      return i;
    }
  }
  if (g_nsigs == g_capsigs) { g_capsigs = g_capsigs ? 2 * g_capsigs : 64; g_sigs = realloc(g_sigs, g_capsigs * sizeof(FuncType)); }
  FuncType *s = &g_sigs[g_nsigs];
  *s = *t;
  s->params = malloc(t->nparams + 1);
  memcpy(s->params, t->params, t->nparams);
  uint32_t id = g_nsigs++;
  pthread_mutex_unlock(&g_sig_lock);
  return id;
}
const FuncType *rt_sig_type(uint32_t id) { return &g_sigs[id]; }

/* ---------------- traps ---------------- */
static _Thread_local jmp_buf *t_trap_jb;
_Thread_local int rt_exit_code;
_Thread_local uint64_t rt_stack_limit;

void rt_trap(int code) {
  if (!t_trap_jb) { fprintf(stderr, "onepass: trap outside of invoke: %s\n", trap_names[code]); abort(); }
  longjmp(*t_trap_jb, code);
}

static void jit_trap_entry(Instance *inst, int code) { (void)inst; rt_trap(code); }

/* ---------------- memory ---------------- */
Memory *rt_memory_new(uint32_t pages, uint32_t max_pages, int has_max) {
  Memory *m = calloc(1, sizeof(Memory));
  void *p = mmap(NULL, MEM_RESERVE, PROT_NONE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
  if (p == MAP_FAILED) { free(m); return NULL; }
  m->base = p;
  m->max_pages = has_max ? max_pages : 65536;
  m->has_max = (uint8_t)has_max;
  if (pages && mprotect(p, pages * WASM_PAGE, PROT_READ | PROT_WRITE)) { munmap(p, MEM_RESERVE); free(m); return NULL; }
  m->pages = pages; m->size = pages * WASM_PAGE;
  return m;
}
void rt_memory_free(Memory *m) {
  if (!m) return;
  munmap(m->base, MEM_RESERVE);
  free(m);
}

uint32_t rt_memory_grow(Instance *inst, uint32_t delta) {
  Memory *m = inst->mem;
  uint32_t old = m->pages;
  if (delta == 0) return old;
  if ((uint64_t)old + delta > m->max_pages) return UINT32_MAX;
  if (mprotect(m->base + m->size, (uint64_t)delta * WASM_PAGE, PROT_READ | PROT_WRITE)) return UINT32_MAX;
  m->pages = old + delta; m->size = (uint64_t)m->pages * WASM_PAGE;
  return old;
}

static void rt_memcopy(Instance *inst, uint32_t dst, uint32_t src, uint32_t n) {
  Memory *m = inst->mem;
  if ((uint64_t)dst + n > m->size || (uint64_t)src + n > m->size) rt_trap(TRAP_MEM_OOB);
  memmove(m->base + dst, m->base + src, n);
}
static void rt_memfill(Instance *inst, uint32_t dst, uint32_t val, uint32_t n) {
  Memory *m = inst->mem;
  if ((uint64_t)dst + n > m->size) rt_trap(TRAP_MEM_OOB);
  memset(m->base + dst, (int)val, n);
}

/* ---------------- calls ---------------- */
uint64_t rt_call(Instance *inst, uint32_t fidx, uint64_t *args) {
  Module *m = inst->mod;
  if (fidx < m->nimported_funcs) {
    FuncRef *r = &inst->imports[fidx];
    if (r->host) return r->host(inst, args, r->host_ctx);
    return rt_call(r->inst, r->fidx, args);
  }
  if (inst->engine == ENGINE_JIT) return jit_call(inst, fidx, args);
  return interp_call(inst, fidx, args);
}

static uint64_t rt_host_call(Instance *inst, uint32_t fidx, uint64_t *args) {
  return rt_call(inst, fidx, args);
}
static uint64_t rt_call_slow(Instance *inst, TableEntry *e, uint64_t *args) {
  (void)inst;
  return rt_call(e->inst, e->fidx, args);
}

int rt_invoke(Instance *inst, uint32_t fidx, const uint64_t *args, uint64_t *result) {
  jmp_buf jb, *saved = t_trap_jb;
  FuncType *t = &inst->mod->types[inst->mod->funcs[fidx].type_idx];
  uint64_t buf[t->nparams + 1];
  memcpy(buf, args, t->nparams * sizeof(uint64_t));
  if (!saved) {
    pthread_t self = pthread_self();
    uint64_t top = (uint64_t)pthread_get_stackaddr_np(self);
    uint64_t sz = pthread_get_stacksize_np(self);
    rt_stack_limit = top - sz + (256 << 10);
    interp_reset_stack();
  }
  int code = setjmp(jb);
  if (code) { t_trap_jb = saved; return code; }
  t_trap_jb = &jb;
  uint64_t r = rt_call(inst, fidx, buf);
  if (result) *result = r;
  t_trap_jb = saved;
  return TRAP_NONE;
}

/* ---------------- big stack thread ---------------- */
typedef struct { void (*fn)(void *); void *arg; } ThreadArg;
static void *thread_main(void *p) { ThreadArg *a = p; a->fn(a->arg); return NULL; }
void rt_run_on_big_stack(void (*fn)(void *), void *arg, size_t stack_bytes) {
  pthread_attr_t at; pthread_attr_init(&at);
  pthread_attr_setstacksize(&at, stack_bytes);
  pthread_t th; ThreadArg a = {fn, arg};
  if (pthread_create(&th, &at, thread_main, &a)) { fn(arg); return; }
  pthread_join(th, NULL);
  pthread_attr_destroy(&at);
}

/* ---------------- instantiation ---------------- */
static uint64_t eval_init(Instance *inst, InitExpr *e) {
  if (e->op == 0x23) return *inst->global_ptrs[e->gidx];
  return e->val;
}

int rt_find_export(Instance *inst, const char *name, uint32_t len, uint8_t kind, uint32_t *idx) {
  Module *m = inst->mod;
  for (uint32_t i = 0; i < m->nexports; i++)
    if (m->exports[i].kind == kind && m->exports[i].name_len == len && !memcmp(m->exports[i].name, name, len)) { *idx = i; return 1; }
  return 0;
}

ExternVal rt_export(Instance *inst, uint32_t ei) {
  Module *m = inst->mod;
  Export *e = &m->exports[ei];
  ExternVal v; memset(&v, 0, sizeof v);
  v.kind = e->kind;
  switch (e->kind) {
  case EXT_FUNC:
    if (e->idx < m->nimported_funcs) { v.func = inst->imports[e->idx]; }
    else { v.func.inst = inst; v.func.fidx = e->idx; }
    v.func_sig = inst->sig_ids[m->funcs[e->idx].type_idx];
    break;
  case EXT_TABLE: v.table = inst->table; break;
  case EXT_MEM: v.mem = inst->mem; break;
  case EXT_GLOBAL:
    v.global = inst->global_ptrs[e->idx];
    v.gtype = m->globals[e->idx].type; v.gmut = m->globals[e->idx].mut;
    break;
  }
  return v;
}

static void set_entry(Instance *inst, TableEntry *te, uint32_t fidx) {
  Module *m = inst->mod;
  te->sig = inst->sig_ids[m->funcs[fidx].type_idx];
  if (fidx < m->nimported_funcs && !inst->imports[fidx].host) {
    /* re-export of another instance's function: point at the real owner */
    FuncRef *r = &inst->imports[fidx];
    Instance *owner = r->inst; uint32_t f = r->fidx;
    while (f < owner->mod->nimported_funcs && !owner->imports[f].host) {
      FuncRef *rr = &owner->imports[f]; owner = rr->inst; f = rr->fidx;
    }
    te->inst = owner; te->fidx = f;
    te->code = owner->func_code ? owner->func_code[f] : NULL;
  } else {
    te->inst = inst; te->fidx = fidx;
    te->code = inst->func_code ? inst->func_code[fidx] : NULL;
  }
}

static int limits_match(uint32_t amin, uint32_t amax, int ahas, const Limits *want) {
  if (amin < want->min) return 0;
  if (want->has_max) { if (!ahas || amax > want->max) return 0; }
  return 1;
}

Instance *rt_instantiate(Module *m, int engine, ResolveFn resolve, void *rctx,
                         char *err, size_t errlen, int *trap_out) {
  if (trap_out) *trap_out = 0;
  Instance *inst = calloc(1, sizeof(Instance));
  inst->mod = m; inst->engine = engine;
  inst->trap_fn = (void *)jit_trap_entry;
  inst->grow_fn = (void *)rt_memory_grow;
  inst->call_slow_fn = (void *)rt_call_slow;
  inst->host_call_fn = (void *)rt_host_call;
  inst->memcpy_fn = (void *)rt_memcopy;
  inst->memfill_fn = (void *)rt_memfill;
  inst->sig_ids = malloc(sizeof(uint32_t) * (m->ntypes + 1));
  for (uint32_t i = 0; i < m->ntypes; i++) inst->sig_ids[i] = rt_sig_id(&m->types[i]);
  inst->imports = calloc(m->nimported_funcs + 1, sizeof(FuncRef));
  inst->globals = calloc(m->nglobals + 1, sizeof(uint64_t));
  inst->global_ptrs = calloc(m->nglobals + 1, sizeof(uint64_t *));
  for (uint32_t i = 0; i < m->nglobals; i++) inst->global_ptrs[i] = &inst->globals[i];

  /* imports */
  for (uint32_t i = 0; i < m->nimports; i++) {
    Import *im = &m->imports[i];
    ExternVal v; memset(&v, 0, sizeof v);
    if (!resolve || !resolve(rctx, im, inst, im->idx, &v) || v.kind != im->kind) {
      snprintf(err, errlen, "unknown import %s.%s", im->module, im->name);
      goto fail;
    }
    switch (im->kind) {
    case EXT_FUNC:
      if (v.func_sig != inst->sig_ids[m->funcs[im->idx].type_idx]) {
        snprintf(err, errlen, "incompatible import type %s.%s", im->module, im->name); goto fail;
      }
      inst->imports[im->idx] = v.func;
      break;
    case EXT_TABLE:
      if (!limits_match(v.table->size, v.table->max, v.table->max != UINT32_MAX, &m->table)) {
        snprintf(err, errlen, "incompatible import type (table)"); goto fail;
      }
      inst->table = v.table;
      break;
    case EXT_MEM:
      if (!limits_match(v.mem->pages, v.mem->max_pages, v.mem->has_max, &m->mem)) {
        snprintf(err, errlen, "incompatible import type (memory)"); goto fail;
      }
      inst->mem = v.mem;
      break;
    case EXT_GLOBAL: {
      Global *g = &m->globals[im->idx];
      if (v.gtype != g->type || v.gmut != g->mut) { snprintf(err, errlen, "incompatible import type (global)"); goto fail; }
      inst->global_ptrs[im->idx] = v.global;
      break;
    }
    }
  }
  if (m->has_mem && !m->mem_imported) {
    inst->mem = rt_memory_new(m->mem.min, m->mem.max, m->mem.has_max);
    if (!inst->mem) { snprintf(err, errlen, "out of memory"); goto fail; }
    inst->own_mem = *inst->mem; /* marker that we own it */
  }
  if (m->has_table && !m->table_imported) {
    Table *t = calloc(1, sizeof(Table));
    t->size = m->table.min; t->max = m->table.has_max ? m->table.max : UINT32_MAX;
    t->entries = calloc(t->size + 1, sizeof(TableEntry));
    for (uint32_t i = 0; i < t->size; i++) t->entries[i].sig = UINT32_MAX;
    inst->table = t;
    inst->own_table.entries = t->entries;
  }
  if (inst->mem) inst->mem_base = inst->mem->base;
  if (inst->table) inst->table_base = inst->table->entries;

  /* globals */
  for (uint32_t i = m->nimported_globals; i < m->nglobals; i++)
    inst->globals[i] = eval_init(inst, &m->globals[i].init);

  /* bounds-check all segments first (Wasm 1.0: no partial initialization) */
  for (uint32_t i = 0; i < m->nelems; i++) {
    uint64_t off = (uint32_t)eval_init(inst, &m->elems[i].offset);
    if (off + m->elems[i].n > inst->table->size) { snprintf(err, errlen, "elements segment does not fit"); goto fail; }
  }
  for (uint32_t i = 0; i < m->ndatas; i++) {
    uint64_t off = (uint32_t)eval_init(inst, &m->datas[i].offset);
    if (off + m->datas[i].len > inst->mem->size) { snprintf(err, errlen, "data segment does not fit"); goto fail; }
  }

  if (engine == ENGINE_JIT) {
    if (jit_compile(inst, err, errlen)) goto fail;
  }

  for (uint32_t i = 0; i < m->nelems; i++) {
    uint32_t off = (uint32_t)eval_init(inst, &m->elems[i].offset);
    for (uint32_t j = 0; j < m->elems[i].n; j++)
      set_entry(inst, &inst->table->entries[off + j], m->elems[i].funcs[j]);
  }
  for (uint32_t i = 0; i < m->ndatas; i++) {
    uint32_t off = (uint32_t)eval_init(inst, &m->datas[i].offset);
    memcpy(inst->mem->base + off, m->datas[i].bytes, m->datas[i].len);
  }

  if (m->start >= 0) {
    int tr = rt_invoke(inst, (uint32_t)m->start, NULL, NULL);
    if (tr) {
      snprintf(err, errlen, "start function trapped: %s", trap_names[tr]);
      if (trap_out) *trap_out = tr;
      /* instance stays alive (its table/memory side effects persist), but report failure */
      return NULL; /* intentionally leaked: other instances may reference it */
    }
  }
  return inst;
fail:
  rt_free(inst);
  return NULL;
}

void rt_free(Instance *inst) {
  if (!inst) return;
  if (inst->own_mem.base) rt_memory_free(inst->mem);
  if (inst->own_table.entries) { free(inst->table->entries); free(inst->table); }
  if (inst->jit) jit_free(inst->jit);
  free(inst->sig_ids); free(inst->imports); free(inst->globals); free(inst->global_ptrs);
  free(inst->func_code);
  free(inst);
}
