# vmmon - minimal x86-64 VMM on Linux/KVM
#
# Design notes:
#  * Out-of-tree build in build/ so the source tree stays clean and
#    `make clean` can never eat a source file.
#  * Sources are discovered per directory, so adding a file needs no edit here.
#  * -MMD -MP generates real header dependencies: no stale objects after a
#    struct in a header changes (a classic VMM debugging trap).
#  * Warnings are errors. In a VMM an ignored warning is a corrupted guest.
#  * The guest payload prefers NASM and falls back to GNU as, producing the
#    same bytes, so the project builds on hosts without NASM.

CC      ?= gcc
BUILD   ?= build

CPPFLAGS += -Iinclude -Isrc -D_GNU_SOURCE -D_FILE_OFFSET_BITS=64
CFLAGS   ?= -O2 -g
CFLAGS   += -std=c11 -Wall -Wextra -Wshadow -Wpointer-arith \
            -Wstrict-prototypes -Wmissing-prototypes -Werror
LDFLAGS  +=
LDLIBS   +=

SRC_DIRS := src src/devices
SRCS     := $(foreach d,$(SRC_DIRS),$(wildcard $(d)/*.c))
OBJS     := $(patsubst %.c,$(BUILD)/%.o,$(SRCS))
DEPS     := $(OBJS:.o=.d)

TARGET   := $(BUILD)/vmmon

FAKEKVM_SO  := $(BUILD)/tests/fakekvm.so
GUEST_BIN   := $(BUILD)/guest/hello.bin
GUEST_PM    := $(BUILD)/guest/pm.bin
GUEST_IDT   := $(BUILD)/guest/idt.bin
GUEST_CRASH := $(BUILD)/guest/crash.bin
GUEST_LM    := $(BUILD)/guest/lm.bin
GUEST_ASM   := guest/hello.asm
GUEST_GAS   := guest/hello_gas.s
GUESTS      := hello pm idt crash
NASM        := $(shell command -v nasm 2>/dev/null)

.PHONY: all clean test test-fake guest run check-kvm install fmt help

all: $(TARGET) $(GUEST_BIN) $(GUEST_PM) $(GUEST_IDT) $(GUEST_CRASH) $(GUEST_LM)

$(TARGET): $(OBJS)
	@mkdir -p $(dir $@)
	$(CC) $(LDFLAGS) -o $@ $(OBJS) $(LDLIBS)
	@echo "  LD      $@"

$(BUILD)/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(CFLAGS) -MMD -MP -c -o $@ $<
	@echo "  CC      $<"

# Flat guest payloads. NASM is authoritative (guest/<n>.asm); the byte-identical
# guest/<n>_gas.s is used when NASM is not installed.
define GUEST_RULE
$(BUILD)/guest/$(1).bin: $(if $(NASM),guest/$(1).asm,guest/$(1)_gas.s)
	@mkdir -p $$(dir $$@)
ifneq ($(NASM),)
	nasm -f bin -o $$@ guest/$(1).asm
	@echo "  NASM    $$@ ($$$$(wc -c < $$@) bytes)"
else
	as --32 -o $(BUILD)/guest/$(1).o guest/$(1)_gas.s
	ld -m elf_i386 -Ttext 0x7c00 -e _start --oformat binary \
		-o $$@ $(BUILD)/guest/$(1).o
	@echo "  AS      $$@ (GNU as fallback, $$$$(wc -c < $$@) bytes)"
endif
endef

$(foreach g,$(GUESTS),$(eval $(call GUEST_RULE,$(g))))

# lm.bin needs a linker script: the page tables must land at fixed physical
# addresses (0x8000/0x9000/0xA000), which the script encodes in the output
# section addresses instead of relying on assembler padding arithmetic.
ifeq ($(NASM),)
$(BUILD)/guest/lm.bin: guest/lm_gas.s guest/lm.ld
	@mkdir -p $(dir $@)
	as --32 -o $(BUILD)/guest/lm.o guest/lm_gas.s
	ld -m elf_i386 -Tguest/lm.ld -e _start --oformat binary \
		-o $@ $(BUILD)/guest/lm.o
	@echo "  AS      $@ (GNU as fallback, $$(wc -c < $@) bytes)"
endif

guest: $(GUEST_BIN) $(GUEST_PM) $(GUEST_IDT) $(GUEST_CRASH) $(GUEST_LM)

# Test-only stand-in for /dev/kvm (see tests/fakekvm.c). Built always so hosts
# without KVM can still exercise the run loop; never linked into vmmon.
$(FAKEKVM_SO): tests/fakekvm.c
	@mkdir -p $(dir $@)
	$(CC) -shared -fPIC -D_GNU_SOURCE -O2 -Wall -Wextra -o $@ $< -ldl
	@echo "  SO      $@"

# Acceptance test for the current milestone.
test: $(TARGET) $(GUEST_BIN) $(GUEST_PM) $(GUEST_IDT) $(GUEST_CRASH) \
      $(GUEST_LM) $(FAKEKVM_SO)
	@sh tests/run_tests.sh $(TARGET) $(GUEST_BIN) $(FAKEKVM_SO) $(GUEST_PM) \
		$(GUEST_IDT) $(GUEST_CRASH) $(GUEST_LM)

# Run the run loop against the fake KVM shim (no hardware needed).
test-fake: all $(FAKEKVM_SO)
	LD_PRELOAD=$(FAKEKVM_SO) ./$(TARGET) -vv -g $(GUEST_BIN)
	LD_PRELOAD=$(FAKEKVM_SO) ./$(TARGET) -vv -g $(GUEST_PM)
	LD_PRELOAD=$(FAKEKVM_SO) ./$(TARGET) -g $(GUEST_IDT)
	LD_PRELOAD=$(FAKEKVM_SO) ./$(TARGET) -vv -g $(GUEST_LM)

# Run the guest; needs /dev/kvm.
run: all
	./$(TARGET) -g $(GUEST_LM)

check-kvm:
	@if [ -r /dev/kvm ] && [ -w /dev/kvm ]; then \
		echo "ok: /dev/kvm present and writable"; \
		ls -l /dev/kvm; \
	else \
		echo "WARN: /dev/kvm missing or not accessible"; \
		echo "      add yourself to the 'kvm' group, or run: sudo modprobe kvm_intel"; \
		echo "      (check: egrep -c 'vmx|svm' /proc/cpuinfo)"; \
	fi

install: $(TARGET)
	install -Dm755 $(TARGET) $(DESTDIR)/usr/local/bin/vmmon

clean:
	rm -rf $(BUILD)

fmt:
	@command -v clang-format >/dev/null 2>&1 || { echo "clang-format not installed"; exit 1; }
	clang-format -i $(SRCS) $(wildcard include/*.h)

help:
	@echo "targets: all (vmmon + guest), guest, test, run, check-kvm, install, fmt, clean"

-include $(DEPS)
