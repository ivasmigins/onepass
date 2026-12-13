CC      ?= clang
CFLAGS  ?= -std=c11 -O2 -g -Wall -Wextra -Wno-gnu-designator -D_DARWIN_C_SOURCE
LDFLAGS ?=
BUILD   := build
SRCS    := $(wildcard src/*.c)
LIBOBJS := $(patsubst src/%.c,$(BUILD)/%.o,$(filter-out src/main.c,$(SRCS)))
SPEC_DIR := third_party/spec-tests

all: $(BUILD)/onepass $(BUILD)/spectest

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
