/* wasi.c - a minimal wasi_snapshot_preview1 host.
 * Implemented: args_get, args_sizes_get, environ_get, environ_sizes_get,
 * clock_time_get, clock_res_get, fd_write, fd_read (stdin), fd_close,
 * fd_seek (stdio: ESPIPE), fd_fdstat_get (stdio), fd_prestat_get (none),
 * proc_exit, random_get, sched_yield. Everything else links to a stub that
 * returns ENOSYS. No filesystem access. */
#include "wasi.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

enum { WASI_ESUCCESS = 0, WASI_EBADF = 8, WASI_EINVAL = 28, WASI_ENOSYS = 52, WASI_ESPIPE = 70 };

static int g_argc; static char **g_argv;
void wasi_set_args(int argc, char **argv) { g_argc = argc; g_argv = argv; }

static uint8_t *mem_at(Instance *in, uint64_t addr, uint64_t len) {
  Memory *m = in->mem;
  if (!m || addr + len > m->size) rt_trap(TRAP_MEM_OOB);
  return m->base + addr;
}
static void st32(Instance *in, uint32_t a, uint32_t v) { memcpy(mem_at(in, a, 4), &v, 4); }
static void st64(Instance *in, uint32_t a, uint64_t v) { memcpy(mem_at(in, a, 8), &v, 8); }
static uint32_t ld32(Instance *in, uint32_t a) { uint32_t v; memcpy(&v, mem_at(in, a, 4), 4); return v; }

#define A(i) ((uint32_t)args[i])
#define HOST(name) static uint64_t name(Instance *in, uint64_t *args, void *ctx)
#define UNUSED (void)in; (void)args; (void)ctx

HOST(w_args_sizes_get) {
  (void)ctx;
  uint32_t sz = 0;
  for (int i = 0; i < g_argc; i++) sz += (uint32_t)strlen(g_argv[i]) + 1;
  st32(in, A(0), (uint32_t)g_argc); st32(in, A(1), sz);
  return WASI_ESUCCESS;
}
HOST(w_args_get) {
  (void)ctx;
  uint32_t argv = A(0), buf = A(1);
  for (int i = 0; i < g_argc; i++) {
    uint32_t n = (uint32_t)strlen(g_argv[i]) + 1;
    memcpy(mem_at(in, buf, n), g_argv[i], n);
    st32(in, argv + 4 * (uint32_t)i, buf);
    buf += n;
  }
  return WASI_ESUCCESS;
}
HOST(w_environ_sizes_get) { (void)ctx; st32(in, A(0), 0); st32(in, A(1), 0); return WASI_ESUCCESS; }
HOST(w_environ_get) { UNUSED; return WASI_ESUCCESS; }
HOST(w_clock_time_get) {
  (void)ctx;
  uint32_t id = A(0);
  struct timespec ts;
  clock_gettime(id == 0 ? CLOCK_REALTIME : CLOCK_MONOTONIC, &ts);
  st64(in, A(2), (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec);
  return WASI_ESUCCESS;
}
HOST(w_clock_res_get) { (void)ctx; st64(in, A(1), 1000); return WASI_ESUCCESS; }
HOST(w_fd_write) {
  (void)ctx;
  uint32_t fd = A(0), iovs = A(1), n = A(2), total = 0;
  if (fd != 1 && fd != 2) return WASI_EBADF;
  FILE *f = fd == 1 ? stdout : stderr;
  for (uint32_t i = 0; i < n; i++) {
    uint32_t p = ld32(in, iovs + 8 * i), len = ld32(in, iovs + 8 * i + 4);
    fwrite(mem_at(in, p, len), 1, len, f);
    total += len;
  }
  st32(in, A(3), total);
  return WASI_ESUCCESS;
}
HOST(w_fd_read) {
  (void)ctx;
  uint32_t fd = A(0), iovs = A(1), n = A(2), total = 0;
  if (fd != 0) return WASI_EBADF;
  for (uint32_t i = 0; i < n; i++) {
    uint32_t p = ld32(in, iovs + 8 * i), len = ld32(in, iovs + 8 * i + 4);
    ssize_t r = read(0, mem_at(in, p, len), len);
    if (r <= 0) break;
    total += (uint32_t)r;
    if ((uint32_t)r < len) break;
  }
  st32(in, A(3), total);
  return WASI_ESUCCESS;
}
HOST(w_fd_close) { UNUSED; return WASI_ESUCCESS; }
HOST(w_fd_seek) { UNUSED; return WASI_ESPIPE; }
HOST(w_fd_fdstat_get) {
  (void)ctx;
  uint32_t fd = A(0), p = A(1);
  if (fd > 2) return WASI_EBADF;
  uint8_t *b = mem_at(in, p, 24);
  memset(b, 0, 24);
  b[0] = 2; /* character device */
  uint64_t rights = ~0ull;
  memcpy(b + 8, &rights, 8); memcpy(b + 16, &rights, 8);
  return WASI_ESUCCESS;
}
HOST(w_fd_prestat_get) { UNUSED; return WASI_EBADF; }
HOST(w_proc_exit) { (void)in; (void)ctx; rt_exit_code = (int)A(0); rt_trap(TRAP_EXIT); }
HOST(w_random_get) { (void)ctx; arc4random_buf(mem_at(in, A(0), A(1)), A(1)); return WASI_ESUCCESS; }
HOST(w_sched_yield) { UNUSED; return WASI_ESUCCESS; }
HOST(w_enosys) { UNUSED; return WASI_ENOSYS; }

typedef struct { const char *name; HostFn fn; } WasiFn;
static const WasiFn wasi_fns[] = {
  {"args_get", w_args_get}, {"args_sizes_get", w_args_sizes_get},
  {"environ_get", w_environ_get}, {"environ_sizes_get", w_environ_sizes_get},
  {"clock_time_get", w_clock_time_get}, {"clock_res_get", w_clock_res_get},
  {"fd_write", w_fd_write}, {"fd_read", w_fd_read}, {"fd_close", w_fd_close},
  {"fd_seek", w_fd_seek}, {"fd_fdstat_get", w_fd_fdstat_get},
  {"fd_prestat_get", w_fd_prestat_get}, {"proc_exit", w_proc_exit},
  {"random_get", w_random_get}, {"sched_yield", w_sched_yield},
};

int wasi_resolve(void *ctx, const Import *im, Instance *importer, uint32_t index, ExternVal *out) {
  (void)ctx;
  memset(out, 0, sizeof *out);
  if (strcmp(im->module, "wasi_snapshot_preview1") || im->kind != EXT_FUNC) return 0;
  out->kind = EXT_FUNC;
  out->func.host = w_enosys;
  for (size_t i = 0; i < sizeof wasi_fns / sizeof wasi_fns[0]; i++)
    if (!strcmp(im->name, wasi_fns[i].name)) { out->func.host = wasi_fns[i].fn; break; }
  /* trust the declared signature (as wasm3 does); all WASI calls are i32/i64 */
  out->func_sig = importer->sig_ids[importer->mod->funcs[index].type_idx];
  return 1;
}
