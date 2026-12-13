/* wasi.h - minimal wasi_snapshot_preview1 host */
#ifndef ONEPASS_WASI_H
#define ONEPASS_WASI_H
#include "runtime.h"
void wasi_set_args(int argc, char **argv);
int wasi_resolve(void *ctx, const Import *im, Instance *importer, uint32_t index, ExternVal *out);
#endif
