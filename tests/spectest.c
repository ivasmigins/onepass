/* spectest.c - runs the official spec testsuite (converted by wast2json)
 * against the interpreter and the JIT, and reports per-file pass rates. */
#include "../src/runtime.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

/* ---------------- minimal JSON ---------------- */
typedef struct J {
  char type; /* o a s n t f z */
  char *str; int len;
  struct J **items; char **keys; int n;
} J;

static const char *jp;
static void jws(void) { while (*jp == ' ' || *jp == '\n' || *jp == '\r' || *jp == '\t') jp++; }
static J *jparse(void);
static char *jstr(int *outlen) {
  jp++;
  size_t cap = 32, n = 0; char *s = malloc(cap);
  while (*jp != '"') {
    char c = *jp++;
    if (c == '\\') {
      c = *jp++;
      if (c == 'u') {
        unsigned v; sscanf(jp, "%4x", &v); jp += 4;
        /* encode as UTF-8 (names in tests may contain any code point) */
        char tmp[4]; int k = 0;
        if (v < 0x80) tmp[k++] = (char)v;
        else if (v < 0x800) { tmp[k++] = (char)(0xC0 | (v >> 6)); tmp[k++] = (char)(0x80 | (v & 0x3F)); }
        else { tmp[k++] = (char)(0xE0 | (v >> 12)); tmp[k++] = (char)(0x80 | ((v >> 6) & 0x3F)); tmp[k++] = (char)(0x80 | (v & 0x3F)); }
        for (int i = 0; i < k; i++) { if (n + 2 > cap) s = realloc(s, cap *= 2); s[n++] = tmp[i]; }
        continue;
      }
      c = c == 'n' ? '\n' : c == 't' ? '\t' : c == 'r' ? '\r' : c == 'b' ? '\b' : c == 'f' ? '\f' : c;
    }
    if (n + 2 > cap) s = realloc(s, cap *= 2);
    s[n++] = c;
  }
  jp++;
  s[n] = 0;
  if (outlen) *outlen = (int)n;
  return s;
}
static J *jparse(void) {
  jws();
  J *j = calloc(1, sizeof(J));
  if (*jp == '{') {
    j->type = 'o'; jp++; jws();
    while (*jp != '}') {
      jws(); char *k = jstr(NULL); jws(); jp++; /* : */
      J *v = jparse();
      j->keys = realloc(j->keys, sizeof(char *) * (j->n + 1));
      j->items = realloc(j->items, sizeof(J *) * (j->n + 1));
      j->keys[j->n] = k; j->items[j->n++] = v;
      jws(); if (*jp == ',') jp++; jws();
    }
    jp++;
  } else if (*jp == '[') {
    j->type = 'a'; jp++; jws();
    while (*jp != ']') {
      J *v = jparse();
      j->items = realloc(j->items, sizeof(J *) * (j->n + 1));
      j->items[j->n++] = v;
      jws(); if (*jp == ',') jp++; jws();
    }
    jp++;
  } else if (*jp == '"') { j->type = 's'; j->str = jstr(&j->len); }
  else if (!strncmp(jp, "true", 4)) { j->type = 't'; jp += 4; }
  else if (!strncmp(jp, "false", 5)) { j->type = 'f'; jp += 5; }
  else if (!strncmp(jp, "null", 4)) { j->type = 'z'; jp += 4; }
  else {
    j->type = 'n'; const char *s = jp;
    while (*jp && strchr("+-0123456789.eE", *jp)) jp++;
    j->str = strndup(s, (size_t)(jp - s));
  }
  return j;
}
static J *jget(J *o, const char *k) {
  if (!o || o->type != 'o') return NULL;
  for (int i = 0; i < o->n; i++) if (!strcmp(o->keys[i], k)) return o->items[i];
  return NULL;
}
static const char *jgets(J *o, const char *k) { J *v = jget(o, k); return v ? v->str : NULL; }
static void jfree(J *j) {
  if (!j) return;
  for (int i = 0; i < j->n; i++) { jfree(j->items[i]); if (j->keys) free(j->keys[i]); }
  free(j->items); free(j->keys); free(j->str); free(j);
}

static uint8_t *read_file(const char *path, size_t *len) {
  FILE *f = fopen(path, "rb");
  if (!f) return NULL;
  fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
  uint8_t *b = malloc((size_t)n + 1);
  if (fread(b, 1, (size_t)n, f) != (size_t)n) { fclose(f); free(b); return NULL; }
  b[n] = 0; fclose(f);
  *len = (size_t)n;
  return b;
}

/* ---------------- spectest host module ---------------- */
typedef struct { char *name; Instance *inst; } Reg;
typedef struct {
  Reg regs[256]; int nregs;     /* registered + named modules */
  Instance *insts[4096]; int ninst;
  Module *mods[4096]; uint8_t *bufs[4096]; int nmods;
  Memory *st_mem; Table st_table; uint64_t st_globals[4];
  int engine;
} Ctx;

static uint64_t host_print(Instance *c, uint64_t *a, void *x) { (void)c; (void)a; (void)x; return 0; }

static uint32_t mk_sig(int np, uint8_t p0, uint8_t p1) {
  uint8_t ps[2] = {p0, p1};
  FuncType t = {.nparams = (uint32_t)np, .params = ps, .nresults = 0};
  return rt_sig_id(&t);
}

static int resolve(void *vctx, const Import *im, Instance *importer, uint32_t index, ExternVal *out) {
  (void)importer; (void)index;
  Ctx *c = vctx;
  const char *mod = im->module, *name = im->name; uint8_t kind = im->kind;
  memset(out, 0, sizeof *out);
  if (!strcmp(mod, "spectest")) {
    out->kind = kind;
    if (kind == EXT_FUNC) {
      out->func.host = host_print;
      if (!strcmp(name, "print")) out->func_sig = mk_sig(0, 0, 0);
      else if (!strcmp(name, "print_i32")) out->func_sig = mk_sig(1, T_I32, 0);
      else if (!strcmp(name, "print_i64")) out->func_sig = mk_sig(1, T_I64, 0);
      else if (!strcmp(name, "print_f32")) out->func_sig = mk_sig(1, T_F32, 0);
      else if (!strcmp(name, "print_f64")) out->func_sig = mk_sig(1, T_F64, 0);
      else if (!strcmp(name, "print_i32_f32")) out->func_sig = mk_sig(2, T_I32, T_F32);
      else if (!strcmp(name, "print_f64_f64")) out->func_sig = mk_sig(2, T_F64, T_F64);
      else return 0;
      return 1;
    }
    if (kind == EXT_GLOBAL) {
      static const char *gn[4] = {"global_i32", "global_i64", "global_f32", "global_f64"};
      static const uint8_t gt[4] = {T_I32, T_I64, T_F32, T_F64};
      for (int i = 0; i < 4; i++) if (!strcmp(name, gn[i])) {
        out->global = &c->st_globals[i]; out->gtype = gt[i]; out->gmut = 0; return 1;
      }
      return 0;
    }
    if (kind == EXT_TABLE && !strcmp(name, "table")) { out->table = &c->st_table; return 1; }
    if (kind == EXT_MEM && !strcmp(name, "memory")) { out->mem = c->st_mem; return 1; }
    return 0;
  }
  for (int i = c->nregs - 1; i >= 0; i--) {
    if (c->regs[i].name[0] == '$') continue;
    if (strlen(c->regs[i].name) == im->module_len && !memcmp(c->regs[i].name, mod, im->module_len)) {
      uint32_t ei;
      if (!rt_find_export(c->regs[i].inst, name, im->name_len, kind, &ei)) return 0;
      *out = rt_export(c->regs[i].inst, ei);
      return 1;
    }
  }
  return 0;
}

static Instance *find_inst(Ctx *c, const char *name) {
  if (!name) return c->ninst ? c->insts[c->ninst - 1] : NULL;
  for (int i = c->nregs - 1; i >= 0; i--) if (!strcmp(c->regs[i].name, name)) return c->regs[i].inst;
  return NULL;
}

static uint64_t parse_val(J *v, uint8_t *type, int *nan_kind) {
  const char *t = jgets(v, "type"), *s = jgets(v, "value");
  *nan_kind = 0;
  *type = !strcmp(t, "i32") ? T_I32 : !strcmp(t, "i64") ? T_I64 : !strcmp(t, "f32") ? T_F32 : T_F64;
  if (!s) return 0;
  if (!strcmp(s, "nan:canonical")) { *nan_kind = 1; return 0; }
  if (!strcmp(s, "nan:arithmetic")) { *nan_kind = 2; return 0; }
  return strtoull(s, NULL, 10);
}

/* run an action; returns trap code, or -1 if the export is missing */
static int do_action(Ctx *c, J *act, uint64_t *res) {
  const char *type = jgets(act, "type");
  Instance *inst = find_inst(c, jgets(act, "module"));
  const char *field = jgets(act, "field");
  int flen = jget(act, "field")->len;
  if (!inst) return -1;
  uint32_t ei;
  if (!strcmp(type, "get")) {
    if (!rt_find_export(inst, field, (uint32_t)flen, EXT_GLOBAL, &ei)) return -1;
    ExternVal v = rt_export(inst, ei);
    *res = *v.global;
    return 0;
  }
  if (!rt_find_export(inst, field, (uint32_t)flen, EXT_FUNC, &ei)) return -1;
  ExternVal fv = rt_export(inst, ei);
  J *args = jget(act, "args");
  uint64_t a[64];
  for (int i = 0; i < args->n && i < 64; i++) { uint8_t t; int nk; a[i] = parse_val(args->items[i], &t, &nk); }
  Instance *target = fv.func.inst ? fv.func.inst : inst;
  uint32_t fidx = fv.func.inst ? fv.func.fidx : inst->mod->exports[ei].idx;
  return rt_invoke(target, fidx, a, res);
}

static int check_result(J *exp, uint64_t r) {
  if (!exp || exp->n == 0) return 1;
  uint8_t t; int nk;
  uint64_t want = parse_val(exp->items[0], &t, &nk);
  if (t == T_F32) {
    uint32_t b = (uint32_t)r;
    if (nk == 1) return (b & 0x7FFFFFFFu) == 0x7FC00000u;
    if (nk == 2) return (b & 0x7FC00000u) == 0x7FC00000u;
    return b == (uint32_t)want;
  }
  if (t == T_F64) {
    if (nk == 1) return (r & 0x7FFFFFFFFFFFFFFFull) == 0x7FF8000000000000ull;
    if (nk == 2) return (r & 0x7FF8000000000000ull) == 0x7FF8000000000000ull;
    return r == want;
  }
  if (t == T_I32) return (uint32_t)r == (uint32_t)want;
  return r == want;
}

typedef struct { int pass, fail, skip; } Stats;
static int verbose;

static Module *load_module(Ctx *c, const char *dir, const char *fname, char *err, int *kind) {
  char path[4096];
  snprintf(path, sizeof path, "%s/%s", dir, fname);
  size_t len; uint8_t *b = read_file(path, &len);
  if (!b) { snprintf(err, 256, "cannot read %s", path); *kind = 1; return NULL; }
  Module *m = wasm_decode(b, len, NULL, err, 256, kind);
  if (!m) { free(b); return NULL; }
  c->mods[c->nmods] = m; c->bufs[c->nmods++] = b;
  return m;
}

static void run_file(const char *json_path, int engine, Stats *st) {
  size_t len; char *txt = (char *)read_file(json_path, &len);
  if (!txt) { fprintf(stderr, "cannot read %s\n", json_path); st->fail++; return; }
  char dir[4096]; snprintf(dir, sizeof dir, "%s", json_path);
  char *slash = strrchr(dir, '/'); if (slash) *slash = 0; else strcpy(dir, ".");
  jp = txt;
  J *root = jparse();
  J *cmds = jget(root, "commands");
  Ctx *c = calloc(1, sizeof(Ctx));
  c->engine = engine;
  c->st_mem = rt_memory_new(1, 2, 1);
  c->st_table.size = 10; c->st_table.max = 20;
  c->st_table.entries = calloc(11, sizeof(TableEntry));
  for (int i = 0; i < 10; i++) c->st_table.entries[i].sig = UINT32_MAX;
  c->st_globals[0] = 666; c->st_globals[1] = 666;
  { float f = 666.6f; uint32_t u; memcpy(&u, &f, 4); c->st_globals[2] = u; }
  { double d = 666.6; memcpy(&c->st_globals[3], &d, 8); }
  int cur_ok = 0;
  for (int i = 0; i < cmds->n; i++) {
    J *cmd = cmds->items[i];
    const char *type = jgets(cmd, "type");
    const char *line = jgets(cmd, "line");
    char err[256] = ""; int kind = 0, ok = 0, skip = 0;
    if (!strcmp(type, "module")) {
      Module *m = load_module(c, dir, jgets(cmd, "filename"), err, &kind);
      Instance *inst = NULL; int tr = 0;
      if (m) inst = rt_instantiate(m, engine, resolve, c, err, sizeof err, &tr);
      ok = inst != NULL;
      cur_ok = ok;
      if (inst) {
        c->insts[c->ninst++] = inst;
        const char *nm = jgets(cmd, "name");
        if (nm) { c->regs[c->nregs].name = strdup(nm); c->regs[c->nregs++].inst = inst; }
      } else {
        c->insts[c->ninst++] = NULL;
      }
    } else if (!strcmp(type, "register")) {
      Instance *inst = find_inst(c, jgets(cmd, "name"));
      if (inst) { c->regs[c->nregs].name = strdup(jgets(cmd, "as")); c->regs[c->nregs++].inst = inst; ok = 1; }
    } else if (!strcmp(type, "assert_return") || !strcmp(type, "action")) {
      uint64_t r = 0;
      int tr = do_action(c, jget(cmd, "action"), &r);
      if (tr == 0) ok = !strcmp(type, "action") || check_result(jget(cmd, "expected"), r);
      if (!ok) snprintf(err, sizeof err, "trap=%d result=0x%llx", tr, (unsigned long long)r);
      if (!cur_ok && tr == -1) { skip = 0; }
    } else if (!strcmp(type, "assert_trap") || !strcmp(type, "assert_exhaustion")) {
      const char *text = jgets(cmd, "text");
      if (jget(cmd, "action")) {
        uint64_t r;
        int tr = do_action(c, jget(cmd, "action"), &r);
        ok = tr > 0 && tr < TRAP_COUNT && text && (!strncmp(text, trap_names[tr], strlen(trap_names[tr])) || !strncmp(text, trap_names[tr], strlen(text)));
        if (!ok) snprintf(err, sizeof err, "got trap %d (%s), want %s", tr, tr > 0 && tr < TRAP_COUNT ? trap_names[tr] : "-", text);
      } else {
        /* assert_trap on a module: start function must trap */
        Module *m = load_module(c, dir, jgets(cmd, "filename"), err, &kind);
        int tr = 0;
        Instance *inst = m ? rt_instantiate(m, engine, resolve, c, err, sizeof err, &tr) : NULL;
        ok = !inst && tr > 0;
      }
    } else if (!strcmp(type, "assert_invalid") || !strcmp(type, "assert_malformed")) {
      const char *mt = jgets(cmd, "module_type");
      if (mt && !strcmp(mt, "text")) skip = 1;
      else {
        Module *m = load_module(c, dir, jgets(cmd, "filename"), err, &kind);
        ok = m == NULL;
        if (!ok) snprintf(err, sizeof err, "module was accepted (expected: %s)", jgets(cmd, "text"));
      }
    } else if (!strcmp(type, "assert_unlinkable") || !strcmp(type, "assert_uninstantiable")) {
      Module *m = load_module(c, dir, jgets(cmd, "filename"), err, &kind);
      int tr = 0;
      Instance *inst = m ? rt_instantiate(m, engine, resolve, c, err, sizeof err, &tr) : NULL;
      ok = m && !inst;
      if (!ok) snprintf(err, sizeof err, "module instantiated (expected: %s)", jgets(cmd, "text"));
    } else {
      skip = 1;
    }
    if (skip) st->skip++;
    else if (ok) st->pass++;
    else {
      st->fail++;
      if (verbose) fprintf(stderr, "  FAIL %s:%s %s: %s\n", json_path, line ? line : "?", type, err);
    }
  }
  /* instances are leaked deliberately: tables may reference each other */
  jfree(root);
  free(txt);
}

typedef struct { int argc; char **argv; int rc; } MainArgs;

static void real_main(void *p) {
  MainArgs *a = p;
  int engines[2] = {ENGINE_INTERP, ENGINE_JIT};
  int which = 3;
  int first = 1;
  for (; first < a->argc && a->argv[first][0] == '-'; first++) {
    if (!strcmp(a->argv[first], "-v")) verbose = 1;
    else if (!strcmp(a->argv[first], "--interp")) which = 1;
    else if (!strcmp(a->argv[first], "--jit")) which = 2;
    else if (!strcmp(a->argv[first], "--guard")) jit_guard_pages = 1;
  }
  Stats tot[2] = {{0}};
  printf("%-28s %20s %20s\n", "file", "interp pass/total", "jit pass/total");
  for (int i = first; i < a->argc; i++) {
    Stats st[2] = {{0}};
    for (int e = 0; e < 2; e++) {
      if (!(which & (1 << e))) continue;
      run_file(a->argv[i], engines[e], &st[e]);
      tot[e].pass += st[e].pass; tot[e].fail += st[e].fail; tot[e].skip += st[e].skip;
    }
    const char *base = strrchr(a->argv[i], '/'); base = base ? base + 1 : a->argv[i];
    char b0[64], b1[64];
    snprintf(b0, sizeof b0, "%d/%d", st[0].pass, st[0].pass + st[0].fail);
    snprintf(b1, sizeof b1, "%d/%d", st[1].pass, st[1].pass + st[1].fail);
    printf("%-28s %20s %20s   (skipped %d text-format)\n", base, b0, b1, st[0].skip > st[1].skip ? st[0].skip : st[1].skip);
  }
  printf("TOTAL interp: %d/%d passed (%.2f%%), %d skipped\n", tot[0].pass, tot[0].pass + tot[0].fail,
         100.0 * tot[0].pass / (tot[0].pass + tot[0].fail + 1e-9), tot[0].skip);
  printf("TOTAL jit:    %d/%d passed (%.2f%%), %d skipped\n", tot[1].pass, tot[1].pass + tot[1].fail,
         100.0 * tot[1].pass / (tot[1].pass + tot[1].fail + 1e-9), tot[1].skip);
  a->rc = (tot[0].fail || tot[1].fail) ? 1 : 0;
}

int main(int argc, char **argv) {
  MainArgs a = {argc, argv, 0};
  rt_run_on_big_stack(real_main, &a, 64u << 20);
  return a.rc;
}
