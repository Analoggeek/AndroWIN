# vmmon - minimal x86-64 VMM on Linux/KVM
#
# Design notes:
#  * Out-of-tree build in build/ so the source tree stays clean and
#    `make clean` can never eat a source file.
#  * Sources are discovered per directory, so adding a file needs no edit here.
#  * -MMD -MP generates real header dependencies: no stale objects after a
#    struct in a header changes (a classic VMM debugging trap).
#  * Warnings are errors. In a VMM an ignored warning is a corrupted guest.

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

.PHONY: all clean test install check-kvm fmt help

all: $(TARGET)

$(TARGET): $(OBJS)
	@mkdir -p $(dir $@)
	$(CC) $(LDFLAGS) -o $@ $(OBJS) $(LDLIBS)
	@echo "  LD      $@"

$(BUILD)/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(CFLAGS) -MMD -MP -c -o $@ $<
	@echo "  CC      $<"

# Acceptance test for the current milestone.
test: $(TARGET)
	@sh tests/run_tests.sh $(TARGET)

# Reminder of the host prerequisite (we do not need it until milestone 1).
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
	@echo "targets: all (default), test, check-kvm, install, fmt, clean"

-include $(DEPS)
