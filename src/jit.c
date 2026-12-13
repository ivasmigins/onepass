#include "runtime.h"
int jit_guard_pages, jit_opt_level = 1;
int jit_compile(Instance *inst, char *err, size_t errlen) { (void)inst; (void)err; (void)errlen; return 0; }
uint64_t jit_call(Instance *inst, uint32_t fidx, uint64_t *args) { return interp_call(inst, fidx, args); }
void jit_free(struct JitCode *jc) { (void)jc; }
size_t jit_code_size(Instance *inst) { (void)inst; return 0; }
