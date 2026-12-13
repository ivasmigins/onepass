CC      ?= clang
CFLAGS  ?= -std=c11 -O2 -g -Wall -Wextra -Wno-gnu-designator -D_DARWIN_C_SOURCE
LDFLAGS ?=
BUILD   := build
SRCS    := $(wildcard src/*.c)
LIBOBJS := $(patsubst src/%.c,$(BUILD)/%.o,$(filter-out src/main.c,$(SRCS)))
SPEC_DIR := third_party/spec-tests

all: $(BUILD)/onepass $(BUILD)/spectest $(BUILD)/fuzz $(BUILD)/test_a64

$(BUILD)/%.o: src/%.c src/*.h | $(BUILD)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD)/onepass: $(LIBOBJS) $(BUILD)/main.o
	$(CC) $(LDFLAGS) $^ -o $@

$(BUILD)/spectest: tests/spectest.c $(LIBOBJS)
	$(CC) $(CFLAGS) $^ -o $@

$(BUILD):
	mkdir -p $(BUILD)

clean:
	rm -rf $(BUILD)

.PHONY: all clean

$(BUILD)/test_a64: tests/test_a64.c src/a64.h | $(BUILD)
	$(CC) $(CFLAGS) $< -o $@

test-a64: $(BUILD)/test_a64
	sh tests/test_a64.sh

spec: $(BUILD)/spectest
	sh tests/run_spec.sh

.PHONY: test-a64 spec

$(BUILD)/fuzz: tests/fuzz.c $(LIBOBJS)
	$(CC) $(CFLAGS) $^ -o $@

fuzz: $(BUILD)/fuzz
	$(BUILD)/fuzz 2000 1

.PHONY: fuzz

traps: $(BUILD)/onepass
	sh tests/run_traps.sh

# full test suite (spec tests need scripts/fetch_deps.sh; wabt for wat2wasm/wast2json)
test: all test-a64 traps fuzz spec

# benchmarks need scripts/fetch_deps.sh to have been run
bench: $(BUILD)/onepass
	sh bench/build.sh
	bash bench/check.sh jit jit-guard wasmtime
	/usr/bin/python3 bench/run.py --reps 9
	/usr/bin/python3 bench/compile.py
	/usr/bin/python3 bench/run.py --reps 9 --engines onepass,onepass:none,onepass:reglocals,onepass:reglocals+fuse,onepass-guard --out bench/results/ablation.json

.PHONY: traps test bench
