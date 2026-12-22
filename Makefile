# libgusgu + gusgu CLI. Plain (GNU) make, no third-party dependencies.
#   make                  build/libgusgu.a and build/gusgu (macOS: IOKit backend; Linux: uvcvideo backend; sim always)
#   make test             unit tests + simulation suites (no device access)
#   make negative-control build/test/gusgu-nogate: the stream gate removed, sim-only (used by tests/gatecheck.py)
#   make install PREFIX=/usr/local
#   make linux-selftest   (Linux only, part of `make test` there) backend vs. a scripted ioctl + fake sysfs; no camera
#   make shim-check      syntax-check src/transport_linux.c on a non-Linux host against tests/linux-shim/ (no Linux needed)
# Cross build for the Pi Zero W (ARMv6, Linux): make CC=arm-linux-gnueabihf-gcc UNAME_S=Linux
# (or build natively on the Pi). The test suites need Python 3 (standard library only); PYTHON selects the
# interpreter, e.g. make test PYTHON="uv run --no-project python". The Linux backend builds natively on a
# Raspberry Pi 400 (gcc 14, kernel 6.18), passes the simulation suites there and has controlled the light on the
# camera there (README "Platform status"). The Pi Zero W cross build is untested.

CC      ?= cc
CFLAGS  ?= -O2 -g
WARN    := -Wall -Wextra -Wno-unused-parameter
STD     := -std=gnu11
CPPFLAGS += -Iinclude -Isrc
UNAME_S ?= $(shell uname -s)
PREFIX  ?= /usr/local
BUILD   := build
PYTHON  ?= python3

PLATFORM_SRC := src/transport_macos.c src/transport_linux.c
LIB_SRC := $(filter-out $(PLATFORM_SRC),$(wildcard src/*.c))
ifeq ($(UNAME_S),Darwin)
  LIB_SRC += src/transport_macos.c
  LDLIBS  += -framework IOKit -framework CoreFoundation -framework CoreMediaIO
endif
ifeq ($(UNAME_S),Linux)
  LIB_SRC += src/transport_linux.c
  LDLIBS  += -lm
endif
CLI_SRC  := $(wildcard cli/*.c)
UNIT_SRC := $(wildcard tests/unit/*.c)

LIB_OBJ := $(LIB_SRC:src/%.c=$(BUILD)/obj/lib/%.o)
CLI_OBJ := $(CLI_SRC:cli/%.c=$(BUILD)/obj/cli/%.o)
NG_OBJ  := $(LIB_SRC:src/%.c=$(BUILD)/obj/nogate/lib/%.o) $(CLI_SRC:cli/%.c=$(BUILD)/obj/nogate/cli/%.o)
UNIT_BIN := $(UNIT_SRC:tests/unit/%.c=$(BUILD)/test/%)

.PHONY: all lib cli test test-unit test-sim negative-control shim-check linux-selftest install clean
all: lib cli
lib: $(BUILD)/libgusgu.a
cli: $(BUILD)/gusgu

$(BUILD)/obj/lib/%.o: src/%.c
	@mkdir -p $(dir $@)
	$(CC) $(STD) $(CFLAGS) $(WARN) $(CPPFLAGS) -MMD -MP -c $< -o $@
$(BUILD)/obj/cli/%.o: cli/%.c
	@mkdir -p $(dir $@)
	$(CC) $(STD) $(CFLAGS) $(WARN) $(CPPFLAGS) -Icli -MMD -MP -c $< -o $@

$(BUILD)/libgusgu.a: $(LIB_OBJ)
	@mkdir -p $(dir $@)
	rm -f $@
	ar rcs $@ $^

$(BUILD)/gusgu: $(CLI_OBJ) $(BUILD)/libgusgu.a
	$(CC) $(CFLAGS) -o $@ $(CLI_OBJ) $(BUILD)/libgusgu.a $(LDLIBS) -lm

# Negative control: the same sources with the stream gate removed. Refuses to run without --sim. Never installed.
$(BUILD)/obj/nogate/lib/%.o: src/%.c
	@mkdir -p $(dir $@)
	$(CC) $(STD) $(CFLAGS) $(WARN) $(CPPFLAGS) -DGUSGU_TEST_NO_GATE=1 -c $< -o $@
$(BUILD)/obj/nogate/cli/%.o: cli/%.c
	@mkdir -p $(dir $@)
	$(CC) $(STD) $(CFLAGS) $(WARN) $(CPPFLAGS) -Icli -DGUSGU_TEST_NO_GATE=1 -c $< -o $@
negative-control: $(BUILD)/test/gusgu-nogate
$(BUILD)/test/gusgu-nogate: $(NG_OBJ)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -o $@ $(NG_OBJ) $(LDLIBS) -lm

$(BUILD)/test/%: tests/unit/%.c $(BUILD)/libgusgu.a
	@mkdir -p $(dir $@)
	$(CC) $(STD) $(CFLAGS) $(WARN) $(CPPFLAGS) -o $@ $< $(BUILD)/libgusgu.a $(LDLIBS) -lm

test-unit: $(UNIT_BIN)
	@set -e; for t in $(UNIT_BIN); do echo "== $$t"; $$t; done

test-sim: all negative-control
	$(PYTHON) tests/gatecheck.py --bin $(BUILD)/gusgu --neg $(BUILD)/test/gusgu-nogate
	$(PYTHON) tests/simcheck.py --bin $(BUILD)/gusgu
	$(PYTHON) tests/clicheck.py --bin $(BUILD)/gusgu

test: test-unit test-sim $(if $(filter Linux,$(UNAME_S)),linux-selftest)

# Linux only: the Linux backend against a scripted ioctl and a fake sysfs tree (no camera, no /dev node is opened).
linux-selftest: $(BUILD)/test/lin_selftest
	$(BUILD)/test/lin_selftest
$(BUILD)/test/lin_selftest: tests/linux-shim/lin_selftest.c src/transport_linux.c $(BUILD)/obj/lib/util.o
	@mkdir -p $(dir $@)
	$(CC) $(STD) $(CFLAGS) $(WARN) $(CPPFLAGS) -o $@ tests/linux-shim/lin_selftest.c $(BUILD)/obj/lib/util.o $(LDLIBS) -lm

# Syntax/warning check of the Linux backend without a Linux toolchain: shim copies of the kernel UAPI headers.
shim-check:
	$(CC) $(STD) -fsyntax-only $(WARN) -D__linux__ -Itests/linux-shim $(CPPFLAGS) src/transport_linux.c

install: all
	install -d $(DESTDIR)$(PREFIX)/bin $(DESTDIR)$(PREFIX)/lib $(DESTDIR)$(PREFIX)/include
	install -m 0755 $(BUILD)/gusgu $(DESTDIR)$(PREFIX)/bin/gusgu
	install -m 0644 $(BUILD)/libgusgu.a $(DESTDIR)$(PREFIX)/lib/libgusgu.a
	install -m 0644 include/gusgu.h $(DESTDIR)$(PREFIX)/include/gusgu.h

clean:
	rm -rf $(BUILD)

-include $(LIB_OBJ:.o=.d) $(CLI_OBJ:.o=.d)
