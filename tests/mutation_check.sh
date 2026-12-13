#!/bin/sh
# Plant known bugs in the JIT one at a time and confirm the differential
# fuzzer notices each (mismatch or crash). Restores src/jit.c afterwards.
cp src/jit.c build/jit.c.orig
run() {
  cp build/jit.c.orig src/jit.c
  sed -i '' "$1" src/jit.c
  if cmp -s src/jit.c build/jit.c.orig; then echo "not applied: $2"; return; fi
  rm -f build/jit.o   # make's 1-second mtime resolution can otherwise miss the edit
  make build/fuzz >/dev/null 2>&1
  if ./build/fuzz 5000 1 >build/mut.log 2>&1; then echo "MISSED   $2"; else echo "detected $2: $(grep -m1 -E 'seed|fuzz' build/mut.log || echo crash)"; fi
}
run 's/LE, LS, GE, HS}/LE, LO, GE, HS}/' "le_u lowered as lt_u"
run 's/E(c, a64_msub(s, rd, tmp, rb, ra));/E(c, a64_msub(s, rd, tmp, ra, rb));/' "rem operands swapped"
run 's/E(c, a64_add_imm(1, X16, ra, (uint32_t)end));/E(c, a64_add_imm(1, X16, ra, (uint32_t)end - 1));/' "bounds check off by one"
run 's/{1, 1, 1, 1, 3, 1, 3, 1, 2, 1, 2, 1, 2, 1}/{1, 1, 1, 1, 3, 1, 1, 1, 2, 1, 2, 1, 2, 1}/' "load16_s zero-extends"
run 's/if (c->vs\[i\].kind == K_LOCAL \&\& c->vs\[i\].idx == j) force_reg(c, i);/if (0) force_reg(c, i);/' "lazy local read not detached on local.set"
run 's/else if (a64_addsub_imm_ok(neg)) { imm = neg; sub = !sub; }/else if (a64_addsub_imm_ok(neg)) { imm = neg; }/' "negative immediate sign lost"
cp build/jit.c.orig src/jit.c
rm -f build/jit.o
make build/fuzz >/dev/null 2>&1
