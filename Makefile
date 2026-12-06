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

# SDL2 for host keyboard input, if the host has it.
#
# Autodetected because the VMM's job does not depend on it: a boot menu can be
# driven with --keys and a headless CI host has no window server at all. `make
# SDL2=1` forces it on (and fails loudly if the headers are missing, which is
# what a packager wants), `make SDL2=0` forces it off.
ifeq ($(SDL2),1)
SDL2_CFLAGS := $(shell pkg-config --cflags sdl2 2>/dev/null)
SDL2_LIBS   := $(shell pkg-config --libs sdl2 2>/dev/null)
ifeq ($(strip $(SDL2_LIBS)),)
$(error SDL2=1 requested but SDL2 development files were not found)
endif
else ifeq ($(SDL2),0)
SDL2_CFLAGS :=
SDL2_LIBS   :=
else
SDL2_LIBS := $(shell pkg-config --libs sdl2 2>/dev/null)
ifeq ($(strip $(SDL2_LIBS)),)
SDL2_CFLAGS :=
SDL2_LIBS   :=
else
SDL2_CFLAGS := $(shell pkg-config --cflags sdl2 2>/dev/null)
endif
endif

ifneq ($(strip $(SDL2_LIBS)),)
CPPFLAGS += -DHAVE_SDL2 $(SDL2_CFLAGS)
LDLIBS   += $(SDL2_LIBS)
endif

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
GUEST_E820  := $(BUILD)/guest/e820.bin
GUEST_S16   := $(BUILD)/guest/serial16.bin
GUEST_BOOT  := $(BUILD)/guest/boot.img
GUEST_ASM   := guest/hello.asm
GUEST_GAS   := guest/hello_gas.s
GUESTS      := hello pm idt crash serial16
NASM        := $(shell command -v nasm 2>/dev/null)

.PHONY: all clean test test-fake guest run check-kvm install fmt help linuxboot-test \
        initramfs debugcon-test

all: $(TARGET) $(GUEST_BIN) $(GUEST_PM) $(GUEST_IDT) $(GUEST_CRASH) \
     $(GUEST_LM) $(GUEST_E820) $(GUEST_S16) $(GUEST_BOOT)

$(TARGET): $(OBJS)
	@mkdir -p $(dir $@)
	$(CC) $(LDFLAGS) -o $@ $(OBJS) $(LDLIBS)
	@echo "  LD      $@"

$(BUILD)/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(CFLAGS) -MMD -MP -c -o $@ $<
	@echo "  CC      $<"

# Flat guest payloads. NASM is authoritative (guest/<n>.asm); the byte-identical
# guest/<n>_gas.s is used when NASM is not installed. hello and serial16 are
# required to be byte-identical, and tests/run_tests.sh diffs their two builds
# whenever NASM is present, so a twin that drifts fails the suite instead of
# quietly changing what a NASM-less host runs.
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

# M12 debug console payload. No NASM twin: it is a test payload and its only job
# is to exercise port 0x402 under both KVM and the fakekvm shim, which is a
# different requirement from the shipped guests' byte-identical twins.
GUEST_DEBUGCON := $(BUILD)/guest/debugcon.bin
GUEST_I8042    := $(BUILD)/guest/i8042.bin

# M13 step 2: a guest that navigates a menu by keyboard rather than reporting
# one key. Same no-NASM-twin reasoning as debugcon.bin -- a test payload.
GUEST_BOOTMENU := $(BUILD)/guest/bootmenu.bin

# M12 step 5 payload: scan PCI config space the way firmware does.
GUEST_PCISCAN := $(BUILD)/guest/pciscan.bin

$(GUEST_PCISCAN): guest/pciscan_gas.s
	@mkdir -p $(BUILD)/guest
	as --32 -o $(BUILD)/guest/pciscan.o guest/pciscan_gas.s
	ld -m elf_i386 -Ttext 0 -e _start --oformat binary \
		-o $@ $(BUILD)/guest/pciscan.o
	@echo "  AS      $@ ($$(wc -c < $@) bytes)"

# M12 step 7: the AHCI disk, driven the way edk2's driver drives it.
AHCI_TEST := $(BUILD)/tests/ahci_test

$(AHCI_TEST): tests/ahci_test.c src/devices/ahci.c $(wildcard include/*.h)
	@mkdir -p $(BUILD)/tests
	$(CC) $(CFLAGS) $(CPPFLAGS) -o $@ tests/ahci_test.c src/devices/ahci.c \
		$(BUILD)/src/log.o

# M12 step 4: the interrupt-hardware ordering rules, asserted against whatever
# /dev/kvm is present.
KVM_ORDER_TEST := $(BUILD)/tests/kvm_order_test

$(KVM_ORDER_TEST): tests/kvm_order_test.c
	@mkdir -p $(BUILD)/tests
	$(CC) $(CFLAGS) $(CPPFLAGS) -o $@ tests/kvm_order_test.c

# M12 step 3: the fw_cfg unit test, linked against the device and its tables.
FWCFG_TEST := $(BUILD)/tests/fwcfg_test

$(FWCFG_TEST): tests/fwcfg_test.c src/devices/fwcfg.c src/devices/fwcfg_files.c \
		src/devices/acpi.c $(wildcard include/*.h)
	@mkdir -p $(BUILD)/tests
	$(CC) $(CFLAGS) $(CPPFLAGS) -o $@ tests/fwcfg_test.c \
		src/devices/fwcfg.c src/devices/fwcfg_files.c src/devices/acpi.c \
		src/log.c

# M13 step 3: the ACPI table unit test. Byte-level, because every field here
# fails silently in a different way -- a bad checksum makes a guest skip the
# table, a short Length makes OVMF walk into the middle of the next one.
ACPI_TEST := $(BUILD)/tests/acpi_test

$(ACPI_TEST): tests/acpi_test.c src/devices/acpi.c src/devices/fwcfg.c \
		src/devices/fwcfg_files.c $(wildcard include/*.h)
	@mkdir -p $(BUILD)/tests
	$(CC) $(CFLAGS) $(CPPFLAGS) -o $@ tests/acpi_test.c \
		src/devices/acpi.c src/devices/fwcfg.c src/devices/fwcfg_files.c \
		src/log.c

# M12 step 3 payload: reads fw_cfg the way OVMF's PEI library does.
GUEST_FWCFG := $(BUILD)/guest/fwcfg.bin

$(GUEST_FWCFG): guest/fwcfg_gas.s
	@mkdir -p $(BUILD)/guest
	as --32 -o $(BUILD)/guest/fwcfg.o guest/fwcfg_gas.s
	ld -m elf_i386 -Ttext 0 -e _start --oformat binary \
		-o $@ $(BUILD)/guest/fwcfg.o
	@echo "  AS      $@ ($$(wc -c < $@) bytes)"

# M12 step 2 payload: a 4 KiB pflash image whose last 16 bytes are the x86 reset
# vector. Built with `ld -Ttext 0` so image offset 0 is linear 0xFFFFF000 once
# the VMM places it to end at 4 GiB.
GUEST_FWRESET := $(BUILD)/guest/fwreset.bin

$(GUEST_FWRESET): guest/fwreset_gas.s
	@mkdir -p $(BUILD)/guest
	as --32 -o $(BUILD)/guest/fwreset.o guest/fwreset_gas.s
	ld -m elf_i386 -Ttext 0 -e _start --oformat binary \
		-o $@ $(BUILD)/guest/fwreset.o
	@echo "  AS      $@ ($$(wc -c < $@) bytes)"

# The PS/2 keyboard payload: programs the controller, unmasks IRQ 1, installs
# a handler, and sleeps in `sti; hlt` until a host key arrives. NASM is
# authoritative (guest/i8042.asm); guest/i8042_gas.s is the byte-identical
# fallback, the same arrangement as the guests built by GUEST_RULE above.
$(GUEST_I8042): $(if $(NASM),guest/i8042.asm,guest/i8042_gas.s)
	@mkdir -p $(BUILD)/guest
ifneq ($(NASM),)
	nasm -f bin -o $@ guest/i8042.asm
	@echo "  NASM    $@ ($$(wc -c < $@) bytes)"
else
	as --32 -o $(BUILD)/guest/i8042.o guest/i8042_gas.s
	ld -m elf_i386 -Ttext 0x7c00 -e _start --oformat binary \
		-o $@ $(BUILD)/guest/i8042.o
	@echo "  AS      $@ ($$(wc -c < $@) bytes)"
endif

# The menu-navigation payload: a sequence of keystrokes, arrows included.
# M13 step 3: a guest that finds the ACPI tables the way an OS does -- scan the
# ROM window for the RSDP, validate it, follow the XSDT, count CPUs.
GUEST_ACPISCAN := $(BUILD)/guest/acpiscan.bin

$(GUEST_ACPISCAN): guest/acpiscan_gas.s
	@mkdir -p $(BUILD)/guest
	as --32 -o $(BUILD)/guest/acpiscan.o guest/acpiscan_gas.s
	ld -m elf_i386 -Ttext 0x7c00 -e _start --oformat binary \
		-o $@ $(BUILD)/guest/acpiscan.o
	@echo "  AS      $@ ($$(wc -c < $@) bytes)"

$(GUEST_BOOTMENU): guest/bootmenu_gas.s
	@mkdir -p $(BUILD)/guest
	as --32 -o $(BUILD)/guest/bootmenu.o guest/bootmenu_gas.s
	ld -m elf_i386 -Ttext 0x7c00 -e _start --oformat binary \
		-o $@ $(BUILD)/guest/bootmenu.o
	@echo "  AS      $@ ($$(wc -c < $@) bytes)"

$(GUEST_DEBUGCON): guest/debugcon_gas.s
	@mkdir -p $(BUILD)/guest
	as --32 -o $(BUILD)/guest/debugcon.o guest/debugcon_gas.s
	ld -m elf_i386 -Ttext 0x7c00 -e _start --oformat binary \
		-o $@ $(BUILD)/guest/debugcon.o
	@echo "  AS      $@ ($$(wc -c < $@) bytes)"

# Payloads whose page tables must land at fixed physical addresses. The NASM
# sources pad themselves (`times (0x400 - ($ - $$))`), so they need no linker
# script; the GNU as fallbacks do, and the script encodes 0x7C00 for .text and
# 0x8000 for .pg so the tables stay put no matter how the code grows.
LDSCRIPT_GUESTS := lm e820

ifeq ($(NASM),)
# One level of $$ per eval expansion: $(1) -> target name, $$@ -> the automatic
# variable after eval, so the recipe needs single-$ automatic variables.
define LDSCRIPT_RULE
$(BUILD)/guest/$(1).bin: guest/$(1)_gas.s guest/lm.ld
	@mkdir -p $(BUILD)/guest
	as --32 -o $(BUILD)/guest/$(1).o guest/$(1)_gas.s
	ld -m elf_i386 -Tguest/lm.ld -e _start --oformat binary \
		-o $(BUILD)/guest/$(1).bin $(BUILD)/guest/$(1).o
	@echo "  AS      $(BUILD)/guest/$(1).bin"
endef

$(foreach g,$(LDSCRIPT_GUESTS),$(eval $(call LDSCRIPT_RULE,$(g))))
else
# Without this branch a NASM host had no rule for these two payloads at all, so
# a clean tree could not be rebuilt -- it only worked because the binaries were
# already in build/.
define LDSCRIPT_NASM_RULE
$(BUILD)/guest/$(1).bin: guest/$(1).asm
	@mkdir -p $(BUILD)/guest
	nasm -f bin -o $$@ guest/$(1).asm
	@echo "  NASM    $$@ ($$$$(wc -c < $$@) bytes)"
endef

$(foreach g,$(LDSCRIPT_GUESTS),$(eval $(call LDSCRIPT_NASM_RULE,$(g))))
endif
# Test-only stand-in for /dev/kvm (see tests/fakekvm.c). Built always so hosts
# without KVM can still exercise the run loop; never linked into vmmon.
$(FAKEKVM_SO): tests/fakekvm.c
	@mkdir -p $(dir $@)
	$(CC) -shared -fPIC -D_GNU_SOURCE -O2 -Wall -Wextra -o $@ $< -ldl
	@echo "  SO      $@"

# Offline checks for the Linux boot protocol layer: header decoding, E820 and
# the zero page. Needs neither KVM nor a kernel, so it runs on every host -- and
# it is the only pre-flight check that can catch a bad boot_params before the
# guest hangs with no output.
LINUXBOOT_TEST := $(BUILD)/tests/linuxboot_test

# The milestone 11 initramfs: a static busybox and an /init that prints a line
# and then hands the console to a shell. Built with busybox's own cpio so the
# image does not depend on which cpio the host happens to have.
INITRAMFS   := $(BUILD)/initramfs.cpio.gz
INITRAMFS_SRC := guest/initramfs/init tools/mkinitramfs

$(INITRAMFS): $(INITRAMFS_SRC)
	@mkdir -p $(dir $@)
	@tools/mkinitramfs $@

# Build it on request; not part of `all`, because it needs a static busybox
# and a host without one should still be able to build the VMM.
initramfs: $(INITRAMFS)

$(LINUXBOOT_TEST): tests/linuxboot_test.c src/linuxboot.c include/linuxboot.h
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ tests/linuxboot_test.c src/linuxboot.c
	@echo "  CC      $@"

# Unit test for the 0x402 debug console. Runs without KVM: the point is the
# device's own behaviour (wide stores, over-long lines, the write-only read),
# which the guest-level test cannot reach because the fake KVM shim does not
# model the 0x66 prefix.
DEBUGCON_TEST := $(BUILD)/tests/debugcon_test

$(DEBUGCON_TEST): tests/debugcon_test.c src/devices/debugcon.c \
                  include/debugcon.h include/devices.h
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ tests/debugcon_test.c \
		src/devices/debugcon.c src/log.c
	@echo "  CC      $@"

# Unit test for the PS/2 keyboard controller. No KVM needed and no firmware:
# the register contract (0x64 is status, 0x60 is data, the command byte round
# trips) is the part a guest-level test can only reach through a real driver.
I8042_TEST := $(BUILD)/tests/i8042_test

$(I8042_TEST): tests/i8042_test.c src/devices/i8042.c \
               include/i8042.h include/devices.h
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ tests/i8042_test.c \
		src/devices/i8042.c src/log.c
	@echo "  CC      $@"

# The boot image is two separately assembled halves (see guest/boot_mbr.asm for
# why): the MBR is linked at 0x7C00, the payload at 0x80000. The VMM maps only
# the first sector and enters it at 0x7C00; the MBR reads sector 1 off the disk
# device into 0x80000, so the second half is data, not code the loader needs.
BOOT_MBR  := $(BUILD)/guest/boot_mbr.bin
BOOT_PAY  := $(BUILD)/guest/boot_payload.bin

# Both halves must come out byte-identical whichever toolchain assembles them:
# the MBR is a 512-byte boot sector and the payload is linked at a fixed
# address, so the NASM and GNU as sources are two spellings of the same bytes.

ifeq ($(NASM),)
$(BOOT_MBR): guest/boot_mbr_gas.s
	@mkdir -p $(BUILD)/guest
	as --32 -o $(BUILD)/guest/boot_mbr.o guest/boot_mbr_gas.s
	ld -m elf_i386 -Ttext 0x7c00 -e _start --oformat binary \
		-o $@ $(BUILD)/guest/boot_mbr.o
	@echo "  AS      $@ ($$(wc -c < $@) bytes)"

$(BOOT_PAY): guest/boot_payload_gas.s
	@mkdir -p $(BUILD)/guest
	as --32 -o $(BUILD)/guest/boot_payload.o guest/boot_payload_gas.s
	ld -m elf_i386 -Ttext 0x80000 -e payload --oformat binary \
		-o $@ $(BUILD)/guest/boot_payload.o
	@echo "  AS      $@ ($$(wc -c < $@) bytes)"
else
$(BOOT_MBR): guest/boot_mbr.asm
	@mkdir -p $(BUILD)/guest
	nasm -f bin -o $@ guest/boot_mbr.asm
	@echo "  NASM    $@ ($$(wc -c < $@) bytes)"

$(BOOT_PAY): guest/boot_payload.asm
	@mkdir -p $(BUILD)/guest
	nasm -f bin -o $@ guest/boot_payload.asm
	@echo "  NASM    $@ ($$(wc -c < $@) bytes)"
endif

# The payload half is padded to a whole 4 KiB region, because that is what the
# MBR reads: it asks for 8 sectors, so anything shorter would make the device
# zero-pad past the end of the image and the guest would run on zeros it invented.
# Padding here means the region on disk always matches the region in memory.
BOOT_PAY_REGION := 4096

$(GUEST_BOOT): $(BOOT_MBR) $(BOOT_PAY)
	@mkdir -p $(dir $@)
	@cat $(BOOT_MBR) > $@
	@dd if=$(BOOT_PAY) of=$@ bs=1 seek=512 conv=notrunc,sparse \
		status=none 2>/dev/null
	@sz=$$(wc -c < $(BOOT_PAY)); \
	 if [ $$sz -gt $(BOOT_PAY_REGION) ]; then \
		echo "Payload is $$sz bytes, region is $(BOOT_PAY_REGION):" >&2; \
		echo "raise BOOT_PAY_REGION here and the length in the MBR." >&2; \
		exit 1; \
	 fi; \
	 dd if=/dev/zero bs=$(BOOT_PAY_REGION) count=1 status=none >> $@
	@echo "  IMG     $@ ($$(wc -c < $@) bytes: 512-byte MBR + pad + " \
		"$(BOOT_PAY_REGION)-byte payload region)"

# /dev/kvm sanity check. Delegates to tools/kvmcheck so a host that cannot run
# the VMM can still run the check, then additionally opens the device from the
# VMM's own perspective (no KVM headers needed here). Exit status is the tool's:
# 0 ok, 1 API mismatch, 3 no device, 4 permission, 5 ioctl error.
check-kvm:
	@$(MAKE) -s -C tools/kvmcheck kvmcheck
	@tools/kvmcheck/kvmcheck; rc=$$?; \
	if [ $$rc -eq 0 ] && [ -x $(TARGET) ]; then $(TARGET) --version; fi; \
	echo "kvmcheck exit=$$rc"; exit $$rc

# Acceptance test for the current milestone.
# run_tests.sh takes its arguments positionally (14=debugcon payload,
# 15=debugcon unit, 16=reset payload, 17=fw_cfg unit, 18=fw_cfg payload). The
# order below is the contract; swapping two of them makes a test report a
# failure against the wrong file, which reads as "the device is broken".
test: $(TARGET) $(GUEST_BIN) $(GUEST_PM) $(GUEST_IDT) $(GUEST_CRASH) \
      $(GUEST_LM) $(GUEST_E820) $(GUEST_BOOT) $(FAKEKVM_SO) $(LINUXBOOT_TEST) \
      $(GUEST_DEBUGCON) $(DEBUGCON_TEST) $(GUEST_FWRESET) \
      $(FWCFG_TEST) $(GUEST_FWCFG) $(KVM_ORDER_TEST) $(GUEST_PCISCAN) \
      $(AHCI_TEST) $(I8042_TEST) $(GUEST_I8042) $(GUEST_BOOTMENU) \
      $(ACPI_TEST) $(GUEST_ACPISCAN)
	@sh tests/run_tests.sh $(TARGET) $(GUEST_BIN) $(FAKEKVM_SO) $(GUEST_PM) \
		$(GUEST_IDT) $(GUEST_CRASH) $(GUEST_LM) $(GUEST_E820) \
		$(GUEST_BOOT) $(BOOT_MBR) $(GUEST_S16) $(LINUXBOOT_TEST) \
		$(INITRAMFS) $(GUEST_DEBUGCON) $(DEBUGCON_TEST) $(GUEST_FWRESET) \
		$(FWCFG_TEST) $(GUEST_FWCFG) $(KVM_ORDER_TEST) $(GUEST_PCISCAN) \
		$(AHCI_TEST) $(I8042_TEST) $(GUEST_I8042) $(GUEST_BOOTMENU) \
		$(ACPI_TEST) $(GUEST_ACPISCAN)

# The Linux boot-protocol checks on their own: seconds, no KVM, no kernel.
linuxboot-test: $(LINUXBOOT_TEST)
	@$(LINUXBOOT_TEST)

# The keyboard controller unit test on its own.
i8042-test: $(I8042_TEST)
	@$(I8042_TEST)

# The debug console unit test on its own.
debugcon-test: $(DEBUGCON_TEST)
	@$(DEBUGCON_TEST)

# Run the run loop against the fake KVM shim (no hardware needed).
test-fake: all $(FAKEKVM_SO)
	LD_PRELOAD=$(FAKEKVM_SO) ./$(TARGET) -vv -g $(GUEST_BIN)
	LD_PRELOAD=$(FAKEKVM_SO) ./$(TARGET) -vv -g $(GUEST_PM)
	LD_PRELOAD=$(FAKEKVM_SO) ./$(TARGET) -vv -g $(GUEST_DEBUGCON)
	LD_PRELOAD=$(FAKEKVM_SO) ./$(TARGET) -vv --firmware $(GUEST_FWRESET)
	LD_PRELOAD=$(FAKEKVM_SO) ./$(TARGET) -vv --firmware $(GUEST_FWCFG)
	LD_PRELOAD=$(FAKEKVM_SO) ./$(TARGET) -g $(GUEST_IDT)
	LD_PRELOAD=$(FAKEKVM_SO) ./$(TARGET) -vv -g $(GUEST_LM)
	LD_PRELOAD=$(FAKEKVM_SO) ./$(TARGET) -vv -g $(GUEST_E820)
	LD_PRELOAD=$(FAKEKVM_SO) ./$(TARGET) -g $(GUEST_S16)
	LD_PRELOAD=$(FAKEKVM_SO) ./$(TARGET) -vv -d $(GUEST_BOOT)
	@$(LINUXBOOT_TEST)

# Nothing here removes a source file: the build never writes outside $(BUILD).
clean:
	rm -rf $(BUILD)
	@echo "  CLEAN   $(BUILD)"

# Run the guest; needs /dev/kvm.
run: all
	./$(TARGET) -d $(GUEST_BOOT)
-include $(DEPS)
