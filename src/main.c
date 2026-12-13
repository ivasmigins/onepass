/* main.c - onepass command line driver.
 *
 *   onepass run [--interp|--jit] [--guard] [--opt=FLAGS] [--time] file.wasm [args...]
 *   onepass compile [--repeat N] [--opt=FLAGS] file.wasm   compile-only timing (JSON line)
 *   onepass validate file.wasm
 */
#include "runtime.h"
#include "wasi.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static double now_ms(void) {
  struct timespec ts; clock_gettime(CLOCK_MONOTONIC_RAW, &ts);
  return ts.tv_sec * 1e3 + ts.tv_nsec / 1e6;
}

static uint8_t *read_file(const char *path, size_t *len) {
  FILE *f = fopen(path, "rb");
  if (!f) return NULL;
  fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
  uint8_t *b = malloc((size_t)n + 1);
  if (fread(b, 1, (size_t)n, f) != (size_t)n) { fclose(f); free(b); return NULL; }
  fclose(f); *len = (size_t)n; return b;
}

static void usage(void) {
  fprintf(stderr,
    "usage: onepass run [--interp|--jit] [--guard] [--opt=reglocals,fuse,imm|none] [--time] file.wasm [args...]\n"
    "       onepass compile [--repeat N] [--opt=...] [--guard] [--dump code.bin] file.wasm\n"
    "       onepass validate file.wasm\n");
  exit(2);
}

static unsigned parse_opt(const char *s) {
  if (!strcmp(s, "none")) return 0;
  if (!strcmp(s, "all")) return JF_ALL;
  unsigned f = 0;
  if (strstr(s, "reglocals")) f |= JF_REGLOCALS;
  if (strstr(s, "fuse")) f |= JF_FUSE;
  if (strstr(s, "imm")) f |= JF_IMM;
  return f;
}

typedef struct { int argc; char **argv; int rc; } Args;

static void cmd_run(void *p) {
  Args *a = p;
  int engine = ENGINE_JIT, timing = 0, i = 0;
  for (; i < a->argc && a->argv[i][0] == '-'; i++) {
    const char *s = a->argv[i];
    if (!strcmp(s, "--interp")) engine = ENGINE_INTERP;
    else if (!strcmp(s, "--jit")) engine = ENGINE_JIT;
    else if (!strcmp(s, "--guard")) jit_guard_pages = 1;
    else if (!strcmp(s, "--time")) timing = 1;
    else if (!strncmp(s, "--opt=", 6)) jit_flags = parse_opt(s + 6);
    else usage();
  }
  if (i >= a->argc) usage();
  const char *path = a->argv[i];
  size_t len; uint8_t *bytes = read_file(path, &len);
  if (!bytes) { fprintf(stderr, "onepass: cannot read %s\n", path); a->rc = 1; return; }
  wasi_set_args(a->argc - i, a->argv + i);
  char err[256]; int kind;
  double t0 = now_ms();
  DecodeOpts o = {.relaxed = 1};
  Module *m = wasm_decode(bytes, len, &o, err, sizeof err, &kind);
  if (!m) { fprintf(stderr, "onepass: %s: %s\n", kind == 1 ? "malformed" : "invalid", err); a->rc = 1; return; }
  double t1 = now_ms();
  int tr = 0;
  Instance *inst = rt_instantiate(m, engine, wasi_resolve, NULL, err, sizeof err, &tr);
  if (!inst) { fprintf(stderr, "onepass: instantiate: %s\n", err); a->rc = 1; return; }
  double t2 = now_ms();
  uint32_t ei;
  if (!rt_find_export(inst, "_start", 6, EXT_FUNC, &ei)) { fprintf(stderr, "onepass: no _start export\n"); a->rc = 1; return; }
  tr = rt_invoke(inst, m->exports[ei].idx, NULL, NULL);
  double t3 = now_ms();
  fflush(stdout);
  if (tr == TRAP_EXIT) a->rc = rt_exit_code;
  else if (tr) { fprintf(stderr, "onepass: trap: %s\n", trap_names[tr]); a->rc = 128 + tr; }
  if (timing)
    fprintf(stderr, "{\"engine\":\"%s\",\"decode_validate_ms\":%.3f,\"instantiate_compile_ms\":%.3f,"
            "\"run_ms\":%.3f,\"code_bytes\":%zu,\"wasm_bytes\":%zu}\n",
            engine == ENGINE_JIT ? "jit" : "interp", t1 - t0, t2 - t1, t3 - t2,
            engine == ENGINE_JIT ? jit_code_size(inst) : 0, len);
}

static void cmd_compile(void *p) {
  Args *a = p;
  int repeat = 1, i = 0;
  const char *dump = NULL;
  for (; i < a->argc && a->argv[i][0] == '-'; i++) {
    const char *s = a->argv[i];
    if (!strcmp(s, "--repeat") && i + 1 < a->argc) repeat = atoi(a->argv[++i]);
    else if (!strcmp(s, "--dump") && i + 1 < a->argc) dump = a->argv[++i];
    else if (!strncmp(s, "--opt=", 6)) jit_flags = parse_opt(s + 6);
    else if (!strcmp(s, "--guard")) jit_guard_pages = 1;
    else usage();
  }
  if (i >= a->argc) usage();
  size_t len; uint8_t *bytes = read_file(a->argv[i], &len);
  if (!bytes) { fprintf(stderr, "onepass: cannot read %s\n", a->argv[i]); a->rc = 1; return; }
  double *dv = malloc(sizeof(double) * (size_t)repeat), *cv = malloc(sizeof(double) * (size_t)repeat);
  size_t code = 0, fcode = 0, code_section = 0;
  for (int r = 0; r < repeat; r++) {
    char err[256]; int kind;
    DecodeOpts o = {.relaxed = 1};
    double t0 = now_ms();
    Module *m = wasm_decode(bytes, len, &o, err, sizeof err, &kind);
    double t1 = now_ms();
    if (!m) { fprintf(stderr, "onepass: %s\n", err); a->rc = 1; return; }
    /* instantiate without running start: compile cost only (wasi stubs) */
    int64_t start = m->start; m->start = -1;
    double t2 = now_ms();
    Instance *inst = rt_instantiate(m, ENGINE_JIT, wasi_resolve, NULL, err, sizeof err, NULL);
    double t3 = now_ms();
    if (!inst) { fprintf(stderr, "onepass: %s\n", err); a->rc = 1; return; }
    m->start = start;
    dv[r] = t1 - t0; cv[r] = t3 - t2;
    code = jit_code_size(inst); fcode = jit_func_code_size(inst); code_section = m->code_bytes;
    if (dump && r == 0) { /* raw code buffer + "name offset" lines for scripts/disasm.sh */
      FILE *f = fopen(dump, "wb");
      if (f) { fwrite(jit_code_base(inst), 1, code, f); fclose(f); }
      for (uint32_t e = 0; e < m->nexports; e++)
        if (m->exports[e].kind == EXT_FUNC)
          fprintf(stderr, "%.*s %zu\n", (int)m->exports[e].name_len, m->exports[e].name,
                  (size_t)((const uint8_t *)inst->func_code[m->exports[e].idx] - jit_code_base(inst)));
    }
    rt_free(inst); wasm_free(m);
  }
  /* report medians */
  for (int x = 0; x < repeat; x++) for (int y = x + 1; y < repeat; y++) {
    if (dv[y] < dv[x]) { double t = dv[x]; dv[x] = dv[y]; dv[y] = t; }
    if (cv[y] < cv[x]) { double t = cv[x]; cv[x] = cv[y]; cv[y] = t; }
  }
  double d = dv[repeat / 2], c = cv[repeat / 2];
  printf("{\"wasm_bytes\":%zu,\"code_section_bytes\":%zu,\"decode_validate_ms\":%.4f,\"compile_instantiate_ms\":%.4f,"
         "\"total_ms\":%.4f,\"mb_per_s\":%.2f,\"code_bytes\":%zu,\"func_code_bytes\":%zu,\"repeat\":%d}\n",
         len, code_section, d, c, d + c, len / 1e6 / ((d + c) / 1e3), code, fcode, repeat);
}

static void cmd_validate(void *p) {
  Args *a = p;
  if (a->argc < 1) usage();
  size_t len; uint8_t *bytes = read_file(a->argv[0], &len);
  if (!bytes) { a->rc = 1; return; }
  char err[256]; int kind;
  DecodeOpts o = {.relaxed = 1};
  Module *m = wasm_decode(bytes, len, &o, err, sizeof err, &kind);
  if (!m) { printf("%s: %s\n", kind == 1 ? "malformed" : "invalid", err); a->rc = 1; return; }
  printf("ok: %u types, %u funcs (%u imported), %zu code bytes\n", m->ntypes, m->nfuncs, m->nimported_funcs, m->code_bytes);
}

int main(int argc, char **argv) {
  if (argc < 3) usage();
  Args a = {argc - 2, argv + 2, 0};
  void (*fn)(void *) = NULL;
  if (!strcmp(argv[1], "run")) fn = cmd_run;
  else if (!strcmp(argv[1], "compile")) fn = cmd_compile;
  else if (!strcmp(argv[1], "validate")) fn = cmd_validate;
  else usage();
  rt_run_on_big_stack(fn, &a, 256u << 20);
  return a.rc;
}
