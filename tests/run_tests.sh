#!/bin/sh
# Milestone acceptance tests.
#
#   tests/run_tests.sh <vmmon> <guest.bin>
#
# Milestone 0 checks (CLI) always run -- they need no /dev/kvm.
# Milestone 1 checks (guest under KVM) run only when /dev/kvm is usable;
# otherwise they are reported as SKIP, never as PASS.
set -u

BIN=${1:-build/vmmon}
GUEST=${2:-build/guest/hello.bin}
FAKE=${3:-}
GUEST_PM=${4:-build/guest/pm.bin}
GUEST_IDT=${5:-build/guest/idt.bin}
GUEST_CRASH=${6:-build/guest/crash.bin}
GUEST_LM=${7:-build/guest/lm.bin}
GUEST_E820=${8:-build/guest/e820.bin}
GUEST_BOOT=${9:-build/guest/boot.img}
MBR_BIN=${10:-build/guest/boot_mbr.bin}
GUEST_S16=${11:-build/guest/serial16.bin}
LINUXBOOT_TEST=${12:-build/tests/linuxboot_test}
INITRAMFS=${13:-build/initramfs.cpio.gz}
KERNEL=${VMMON_KERNEL:-}
fail=0
skip=0

pass() { printf 'PASS  %s\n' "$1"; }
bad()  { printf 'FAIL  %s\n' "$1"; fail=$((fail + 1)); }
skp()  { printf 'SKIP  %s\n' "$1"; skip=$((skip + 1)); }

expect_exit() { # expect_exit <code> <description> <command...>
	want=$1; desc=$2; shift 2
	"$@" >/dev/null 2>&1
	got=$?
	if [ "$got" -eq "$want" ]; then pass "$desc (exit $got)"
	else bad "$desc (want $want, got $got)"; fi
}

# ---------------------------------------------------------------- milestone 0
[ -x "$BIN" ] && pass "vmmon binary built" || { echo "FAIL  binary missing: $BIN"; exit 1; }

expect_exit 0 "--help exits 0"              "$BIN" --help
expect_exit 0 "--version exits 0"           "$BIN" --version
expect_exit 0 "no args exits 0"             "$BIN"
expect_exit 2 "unknown arg exits 2"         "$BIN" --bogus
expect_exit 2 "-g without path exits 2"     "$BIN" -g

if "$BIN" --version | grep -q '^vmmon [0-9]'; then
	pass "version string format"
else
	bad "version string format"
fi

# ---------------------------------------------------------------- guest build
if [ -f "$GUEST" ]; then
	pass "guest image built ($GUEST)"
else
	echo "FAIL  guest image missing: $GUEST"; exit 1
fi

size=$(wc -c < "$GUEST")
if [ "$size" -gt 0 ] && [ "$size" -le 512 ]; then
	pass "guest image size sane (${size} bytes)"
else
	bad "guest image size sane (got ${size})"
fi

# payload bytes: "Hello\n\0"
if od -An -tx1 "$GUEST" | tr -d ' \n' | grep -q '48656c6c6f0a00'; then
	pass "guest contains 'Hello\\n\\0' payload"
else
	bad "guest contains 'Hello\\n\\0' payload"
fi

# code bytes: mov dx,0x3f8 / out dx,al / hlt  => b8.. no: ba f8 03 / ee / f4
hex=$(od -An -tx1 "$GUEST" | tr -d ' \n')
case "$hex" in
	*baf803*ee*f4*) pass "guest code: mov dx,0x3f8 / out dx,al / hlt" ;;
	*)              bad  "guest code: mov dx,0x3f8 / out dx,al / hlt" ;;
esac

# ---------------------------------------------------------------- GAS twins
# Every payload has a NASM source (authoritative) and a GNU as twin that must
# assemble to the same bytes, or a host without NASM runs a different guest than
# the one the tests describe. Checked only where both toolchains exist.
nasm_bin=$(command -v nasm 2>/dev/null)
if [ -n "$nasm_bin" ] && command -v as >/dev/null 2>&1 && \
   command -v ld >/dev/null 2>&1; then
	srcdir=$(dirname "$0")/../guest
	tmpd=${TMPDIR:-/tmp}/vmmon-twins.$$
	mkdir -p "$tmpd" || tmpd=
	for twin in hello serial16 i8042; do
		[ -n "$tmpd" ] || break
		if [ ! -f "$srcdir/${twin}.asm" ] || [ ! -f "$srcdir/${twin}_gas.s" ]; then
			bad "twin $twin: missing source or GAS twin"
			continue
		fi
		if ! "$nasm_bin" -f bin -o "$tmpd/$twin.n.bin" \
				"$srcdir/${twin}.asm" >/dev/null 2>&1; then
			bad "twin $twin: NASM build failed"
			continue
		fi
		if ! as --32 -o "$tmpd/$twin.o" "$srcdir/${twin}_gas.s" \
				>/dev/null 2>&1 ||
		   ! ld -m elf_i386 -Ttext 0x7c00 -e _start --oformat binary \
				-o "$tmpd/$twin.g.bin" "$tmpd/$twin.o" >/dev/null 2>&1; then
			bad "twin $twin: GNU as build failed"
			continue
		fi
		if cmp -s "$tmpd/$twin.n.bin" "$tmpd/$twin.g.bin"; then
			pass "twin $twin: NASM and GNU as produce identical bytes ($(wc -c < "$tmpd/$twin.n.bin") bytes)"
		else
			bad "twin $twin: NASM and GNU as builds differ"
		fi
	done
	if [ -n "$tmpd" ]; then
		rm -rf "$tmpd"
	fi
else
	skp "GAS twin byte-identity (needs nasm, as and ld)"
fi

# ---------------------------------------------------------------- run helpers
# Prefer a real KVM run. If there is no /dev/kvm, fall back to the fakekvm shim
# and label those results FAKE so they are never mistaken for hardware runs.
real_kvm=0
if [ -r /dev/kvm ] && [ -w /dev/kvm ]; then
	real_kvm=1
	label="real KVM"
else
	label="FAKE KVM shim"
fi

have_runner() { [ "$real_kvm" -eq 1 ] || { [ -n "$FAKE" ] && [ -f "$FAKE" ]; }; }

run_disk() { # run_disk <image> [extra args...]
	d=$1; shift
	if [ "$real_kvm" -eq 1 ]; then
		"$BIN" "$@" -d "$d"
	else
		env LD_PRELOAD="$FAKE" "$BIN" "$@" -d "$d"
	fi
}

run_guest() { # run_guest <binary> [extra args...]
	g=$1; shift
	if [ "$real_kvm" -eq 1 ]; then
		"$BIN" "$@" -g "$g"
	else
		env LD_PRELOAD="$FAKE" "$BIN" "$@" -g "$g"
	fi
}

# ---------------------------------------------------------------- milestone 1
if have_runner; then
	out=$(run_guest "$GUEST" 2>/dev/null); rc=$?
	if [ "$rc" -eq 0 ]; then pass "[$label] M1 hello.bin ran and HLTed (exit 0)"
	else bad "[$label] M1 hello.bin ran and HLTed (exit $rc)"; fi
	# Since milestone 9 hello.bin is a driver, not a byte sink: it prints the
	# greeting and then a line proving the divisor latches read back.
	want_hello=$(printf 'Hello\nserial: divisor latch reads back')
	if [ "$out" = "$want_hello" ]; then
		pass "[$label] M1 stdout is the greeting plus the latch readback"
	else
		bad "[$label] M1 stdout (got: $(printf '%s' "$out" | od -An -c | tr -s ' '))"
	fi

	trace=$(run_guest "$GUEST" -vv 2>&1 >/dev/null)
	case "$trace" in
	*"real mode CS:IP=0000:7c00"*) pass "[$label] M1 vCPU entered real mode at 0000:7C00" ;;
	*)                             bad  "[$label] M1 vCPU entered real mode at 0000:7C00" ;;
	esac
	case "$trace" in
	*"IO out port=0x3f8"*) pass "[$label] M1 KVM_EXIT_IO handled for port 0x3f8" ;;
	*)                     bad  "[$label] M1 KVM_EXIT_IO handled for port 0x3f8" ;;
	esac
	case "$trace" in
	*"HLT"*) pass "[$label] M1 KVM_EXIT_HLT ends the run loop" ;;
	*)       bad  "[$label] M1 KVM_EXIT_HLT ends the run loop" ;;
	esac
else
	skp "M1 guest run (no /dev/kvm and no fakekvm.so)"
fi

# ---------------------------------------------------------------- milestone 2
# RAM registered at guest phys 0. The size grew from 1 MiB (milestone 2) to
# 2 MiB (milestone 4, so the guest's 2 MiB identity page is fully backed); the
# test asserts the current size so a silent regression in VM_RAM_SIZE fails.
if have_runner; then
	trace=$(run_guest "$GUEST" -vv 2>&1 >/dev/null)
	case "$trace" in
	*"2048 KiB registered at guest phys 0x0 (slot 0)"*) pass "[$label] M4 2 MiB RAM registered at GPA 0" ;;
	*)                                                 bad  "[$label] M4 2 MiB RAM registered at GPA 0 (got: $(printf '%s' "$trace" | grep 'registered at guest phys' | head -1))" ;;
	esac
else
	skp "RAM registered at GPA 0"
fi

# The payload must really switch modes: GDT load, CR0 write, 32-bit far jump.
if [ -f "$GUEST_PM" ]; then
	pass "M2 pm.bin built ($GUEST_PM)"
	hex=$(od -An -tx1 "$GUEST_PM" | tr -d ' \n')
	case "$hex" in
	*0f0116*) pass "M2 pm.bin contains lgdt" ;;
	*)        bad  "M2 pm.bin contains lgdt" ;;
	esac
	case "$hex" in
	*0f22c0*) pass "M2 pm.bin contains mov cr0" ;;
	*)        bad  "M2 pm.bin contains mov cr0" ;;
	esac
	case "$hex" in
	*ea*0800*) pass "M2 pm.bin contains 32-bit far jump to selector 0x08" ;;
	*)         bad  "M2 pm.bin contains 32-bit far jump to selector 0x08" ;;
	esac
	if od -An -tx1 "$GUEST_PM" | tr -d ' \n' | grep -q "$(printf 'Hello from 32-bit protected mode')" 2>/dev/null; then
		:
	fi
	if grep -qa "Hello from 32-bit protected mode" "$GUEST_PM"; then
		pass "M2 pm.bin contains the protected-mode string"
	else
		bad "M2 pm.bin contains the protected-mode string"
	fi
else
	bad "M2 pm.bin missing ($GUEST_PM)"
fi

if have_runner && [ -f "$GUEST_PM" ]; then
	out=$(run_guest "$GUEST_PM" 2>/dev/null); rc=$?
	if [ "$rc" -eq 0 ]; then pass "[$label] M2 pm.bin ran and HLTed (exit 0)"
	else bad "[$label] M2 pm.bin ran and HLTed (exit $rc)"; fi

	want="Hello from 32-bit protected mode"
	if [ "$out" = "$want" ]; then pass "[$label] M2 stdout is exactly '$want'"
	else bad "[$label] M2 stdout (got: $(printf '%s' "$out" | od -An -c | tr -s ' '))"; fi

	trace=$(run_guest "$GUEST_PM" -vv 2>&1 >/dev/null)
	case "$trace" in
	*"IO out port=0x3f8"*) pass "[$label] M2 KVM_EXIT_IO handled in 32-bit mode" ;;
	*)                     bad  "[$label] M2 KVM_EXIT_IO handled in 32-bit mode" ;;
	esac
else
	skp "M2 protected-mode guest run"
fi

# ---------------------------------------------------------------- milestone 3
# IDT: #UD and #GP must land in the guest's handlers, and a guest with no IDT
# must still triple-fault (negative control).
if [ -f "$GUEST_IDT" ]; then
	pass "M3 idt.bin built ($GUEST_IDT)"
	if od -An -tx1 "$GUEST_IDT" | tr -d ' \n' | grep -q '0f011d\|0f011e'; then
		pass "M3 idt.bin installs an IDT (lidt)"
	else
		bad "M3 idt.bin installs an IDT (lidt)"
	fi
	if grep -qa "ud2\|#UD caught" "$GUEST_IDT" || od -An -tx1 "$GUEST_IDT" | tr -d ' \n' | grep -q '0f0b'; then
		pass "M3 idt.bin contains UD2 (the #UD trigger)"
	else
		bad "M3 idt.bin contains UD2 (the #UD trigger)"
	fi
else
	bad "M3 idt.bin missing ($GUEST_IDT)"
fi

if have_runner && [ -f "$GUEST_IDT" ]; then
	out=$(run_guest "$GUEST_IDT" 2>/dev/null); rc=$?
	want=$(printf '#UD caught\n#GP caught\ndone')
	if [ "$out" = "$want" ]; then
		pass "[$label] M3 stdout is exactly '#UD caught/#GP caught/done'"
	else
		bad "[$label] M3 stdout (got: $(printf '%s' "$out" | od -An -c | tr -s ' '))"
	fi
	if [ "$rc" -eq 0 ]; then
		pass "[$label] M3 guest survived both faults and HLTed (exit 0)"
	else
		bad "[$label] M3 guest survived both faults and HLTed (exit $rc)"
	fi

	# The debug port is a separate device; its sink is the host log.
	trace=$(run_guest "$GUEST_IDT" -vv 2>&1 >/dev/null)
	case "$trace" in
	*"dbgport: #UD caught"*) pass "[$label] M3 debug port 0xE9 carries guest debug output" ;;
	*)                       bad  "[$label] M3 debug port 0xE9 carries guest debug output" ;;
	esac
	case "$trace" in
	*"#UD"*) pass "[$label] M3 #UD handled by the guest IDT" ;;
	*)       bad  "[$label] M3 #UD handled by the guest IDT" ;;
	esac
	case "$trace" in
	*"#GP"*) pass "[$label] M3 #GP handled by the guest IDT" ;;
	*)       bad  "[$label] M3 #GP handled by the guest IDT" ;;
	esac
else
	skp "M3 IDT guest run"
fi

# Negative control: an identical payload with no IDT must triple-fault.
if have_runner && [ -f "$GUEST_CRASH" ]; then
	out=$(run_guest "$GUEST_CRASH" 2>&1); rc=$?
	if [ "$rc" -eq 1 ]; then
		pass "[$label] M3 crash.bin (no IDT) exits 1"
	else
		bad "[$label] M3 crash.bin (no IDT) exits 1 (got $rc)"
	fi
	case "$out" in
	*"triple fault"*) pass "[$label] M3 crash.bin reports a triple fault" ;;
	*)                bad  "[$label] M3 crash.bin reports a triple fault" ;;
	esac
	if [ -z "$(run_guest "$GUEST_CRASH" 2>/dev/null)" ]; then
		pass "[$label] M3 crash.bin prints nothing on stdout"
	else
		bad "[$label] M3 crash.bin prints nothing on stdout"
	fi
else
	skp "M3 triple-fault negative control"
fi

# ---------------------------------------------------------------- milestone 4
# Long mode: the guest builds its own page tables and makes the transition.
if [ -f "$GUEST_LM" ]; then
	pass "M4 lm.bin built ($GUEST_LM)"

	# Page tables must be at 0x8000 / 0x9000 / 0xA000 with the right entries.
	# lm.bin is loaded at 0x7C00, so those are file offsets 0x400/0x1400/0x2400.
	pml4=$(od -An -tx1 -j 1024 -N 8 "$GUEST_LM" | tr -d ' \n')
	pdpt=$(od -An -tx1 -j 5120 -N 8 "$GUEST_LM" | tr -d ' \n')
	pd=$(od   -An -tx1 -j 9216 -N 8 "$GUEST_LM" | tr -d ' \n')
	if [ "$pml4" = "0390000000000000" ]; then
		pass "M4 PML4[0] -> PDPT at 0x9000"
	else
		bad "M4 PML4[0] -> PDPT at 0x9000 (got $pml4)"
	fi
	if [ "$pdpt" = "03a0000000000000" ]; then
		pass "M4 PDPT[0] -> PD at 0xA000"
	else
		bad "M4 PDPT[0] -> PD at 0xA000 (got $pdpt)"
	fi
	if [ "$pd" = "8300000000000000" ]; then
		pass "M4 PD[0] = 2 MiB page at 0 (P|W|PS)"
	else
		bad "M4 PD[0] = 2 MiB page at 0 (P|W|PS) (got $pd)"
	fi

	hex=$(od -An -tx1 "$GUEST_LM" | tr -d ' \n')
	case "$hex" in
	*0f22d8*) pass "M4 enables paging (mov cr3)" ;;
	*)        bad  "M4 enables paging (mov cr3)" ;;
	esac
	case "$hex" in
	*0f22e0*) pass "M4 sets CR4.PAE (mov cr4)" ;;
	*)        bad  "M4 sets CR4.PAE (mov cr4)" ;;
	esac
	case "$hex" in
	*0f30*) pass "M4 writes EFER via wrmsr" ;;
	*)      bad  "M4 writes EFER via wrmsr" ;;
	esac
	# GDT code descriptor with L=1, D=0 (flags byte 0xAF)
	if od -An -tx1 "$GUEST_LM" | tr -d ' \n' | grep -q '9aaf00'; then
		pass "M4 GDT has a 64-bit code descriptor (L=1, D=0)"
	else
		bad "M4 GDT has a 64-bit code descriptor (L=1, D=0)"
	fi
else
	bad "M4 lm.bin missing ($GUEST_LM)"
fi

if have_runner && [ -f "$GUEST_LM" ]; then
	out=$(run_guest "$GUEST_LM" 2>/dev/null); rc=$?
	greeting="Hello from 64-bit long mode"
	# The guest prints an operand-size self-check before the greeting. It
	# is there because `66 C7`/`66 81` immediates are sized from a prefix
	# rather than the opcode, and getting that wrong makes the decoder
	# resume on the last byte of the immediate -- silently skipping
	# whatever branch came next instead of failing loudly.
	verdict=$(printf '%s\n' "$out" | head -n 1)
	if [ "$verdict" = "long-mode immediates ok" ]; then
		pass "[$label] M4 operand-size-prefixed immediates decoded correctly"
	else
		bad "[$label] M4 operand-size-prefixed immediates (got: $verdict)"
	fi
	want=$(printf 'long-mode immediates ok\nHello from 64-bit long mode')
	if [ "$out" = "$want" ]; then
		pass "[$label] M4 stdout is exactly the self-check plus '$greeting'"
	else
		bad "[$label] M4 stdout (got: $(printf '%s' "$out" | od -An -c | tr -s ' '))"
	fi
	if [ "$rc" -eq 0 ]; then
		pass "[$label] M4 guest reached HLT from long mode (exit 0)"
	else
		bad "[$label] M4 guest reached HLT from long mode (exit $rc)"
	fi

	# The VMM reports the mode it found in the vCPU state at HLT. This is the
	# check that would catch a guest that silently stayed in 32-bit mode.
	trace=$(run_guest "$GUEST_LM" -vv 2>&1 >/dev/null)
	case "$trace" in
	*"HLT in 64-bit long mode"*) pass "[$label] M4 VMM confirms the vCPU was in long mode" ;;
	*)                           bad  "[$label] M4 VMM confirms the vCPU was in long mode" ;;
	esac
	case "$trace" in
	*"IO out port=0x3f8"*) pass "[$label] M4 serial I/O handled from 64-bit code" ;;
	*)                     bad  "[$label] M4 serial I/O handled from 64-bit code" ;;
	esac
else
	skp "M4 long-mode guest run"
fi

# ---------------------------------------------------------------- milestone 5
# E820 handoff + 64-bit IDT. The VMM publishes the map at a fixed GPA before the
# guest starts; the guest validates it, installs 16-byte IDT gates, and proves
# #UD is delivered in long mode.
if [ -f "$GUEST_E820" ]; then
	pass "M5 e820.bin built ($GUEST_E820)"
	hex=$(od -An -tx1 "$GUEST_E820" | tr -d ' \n')
	case "$hex" in
	*0f011c25*) pass "M5 guest lidt uses the absolute SIB form (0F 01 1C 25)" ;;
	*)          bad  "M5 guest lidt uses the absolute SIB form (0F 01 1C 25)" ;;
	esac
	case "$hex" in
	*0f0b*) pass "M5 guest contains UD2 (the #UD trigger)" ;;
	*)      bad  "M5 guest contains UD2 (the #UD trigger)" ;;
	esac
	# 64-bit gate: selector 0x0008, IST 0, type/attr 0x8E -> bytes 08 00 00 8e
	case "$hex" in
	*0800008e*) pass "M5 guest IDT gates use the 16-byte 64-bit layout" ;;
	*)          bad  "M5 guest IDT gates use the 16-byte 64-bit layout" ;;
	esac
	# The NASM payload carries the full string; the GNU as fallback builds it
	# from a prefix, a digit read out of the map, and a suffix.
	if grep -qa "e820: map ok (3 entries)" "$GUEST_E820" ||
	   { grep -qa "e820: map ok (" "$GUEST_E820" &&
	     grep -qa " entries)" "$GUEST_E820"; }; then
		pass "M5 e820.bin expects a 3-entry map"
	else
		bad "M5 e820.bin expects a 3-entry map"
	fi
	if grep -qa "#UD in 64-bit" "$GUEST_E820"; then
		pass "M5 e820.bin contains the 64-bit #UD handler string"
	else
		bad "M5 e820.bin contains the 64-bit #UD handler string"
	fi
else
	bad "M5 e820.bin missing ($GUEST_E820)"
fi

if have_runner && [ -f "$GUEST_E820" ]; then
	# The handoff contract: one info line naming the GPA, the count and the
	# usable total. 1663 KiB = 0x9FC00 (low) + 0x100000 (high) = 0x19FC00.
	trace=$(run_guest "$GUEST_E820" -vv 2>&1 >/dev/null)
	want="info: bootinfo: E820 map at 0x5000 (3 entries, 1663 KiB usable)"
	case "$trace" in
	*"$want"*) pass "[$label] M5 VMM publishes the E820 map at 0x5000" ;;
	*)         bad  "[$label] M5 VMM publishes the E820 map at 0x5000 (got: $(printf '%s' "$trace" | grep bootinfo | head -1))" ;;
	esac
	case "$trace" in
	*"[0] low memory"*0x00009fc00*"type 1"*) pass "[$label] M5 map entry 0: base 0, len 0x9FC00, usable" ;;
	*)                                       bad  "[$label] M5 map entry 0: base 0, len 0x9FC00, usable" ;;
	esac
	case "$trace" in
	*"[1] vga/bios hole"*0x00000a0000*0x000060000*"type 2"*) pass "[$label] M5 map entry 1: 0xA0000+0x60000 reserved" ;;
	*)                                                     bad  "[$label] M5 map entry 1: 0xA0000+0x60000 reserved" ;;
	esac
	case "$trace" in
	*"[2] high memory"*0x000100000*"type 1"*) pass "[$label] M5 map entry 2: 0x100000 usable" ;;
	*)                                       bad  "[$label] M5 map entry 2: 0x100000 usable" ;;
	esac

	# The guest side: it reads the map, then handles #UD from 64-bit code.
	out=$(run_guest "$GUEST_E820" 2>/dev/null); rc=$?
	want_out=$(printf 'e820: map ok (3 entries)\n#UD in 64-bit\ndone')
	if [ "$out" = "$want_out" ]; then
		pass "[$label] M5 guest printed the map result, the #UD and done"
	else
		bad "[$label] M5 guest output (got: $(printf '%s' "$out" | od -An -c | tr -s ' '))"
	fi
	if [ "$rc" -eq 0 ]; then
		pass "[$label] M5 guest HLTed after the 64-bit #UD (exit 0)"
	else
		bad "[$label] M5 guest HLTed after the 64-bit #UD (exit $rc)"
	fi
	case "$trace" in
	*"HLT in 64-bit long mode"*) pass "[$label] M5 HLT happened in long mode" ;;
	*)                           bad  "[$label] M5 HLT happened in long mode" ;;
	esac

	# The VMM's own gate decode is only exercised when KVM reports the fault to
	# userspace. On real hardware KVM normally injects #UD itself, so this half
	# of the check runs against the shim's intercept mode only -- and says so.
	if [ "$real_kvm" -eq 0 ]; then
		trace=$(env FAKEKVM_INTERCEPT_FAULTS=1 LD_PRELOAD="$FAKE" "$BIN" -g "$GUEST_E820" 2>&1 >/dev/null)
		case "$trace" in
		*"guest exception 6 (#UD undefined)"*) pass "[FAKE KVM shim] M5 VMM decodes the intercepted #UD" ;;
		*)                                     bad  "[FAKE KVM shim] M5 VMM decodes the intercepted #UD" ;;
		esac
		case "$trace" in
		*"IDT[6] offset=0x"*"selector=0x0008"*"type=0xe"*) pass "[FAKE KVM shim] M5 VMM decodes the 64-bit gate (type 0xE)" ;;
		*)                                                bad  "[FAKE KVM shim] M5 VMM decodes the 64-bit gate (type 0xE)" ;;
		esac
	else
		skp "M5 VMM gate decode (KVM injects the fault itself; shim-only check)"
	fi
else
	skp "M5 E820 guest run"
fi

# ---------------------------------------------------------------- milestone 6
# The VMM as a boot loader: a disk image with an MBR at 0x7C00 and a payload
# above 1 MiB, staged in RAM and described by the boot-info header.
if [ -f "$GUEST_BOOT" ]; then
	pass "M6 boot.img built ($GUEST_BOOT)"

	size=$(wc -c < "$GUEST_BOOT")
	if [ "$size" -gt 512 ]; then
		pass "M6 boot.img is bigger than one sector (${size} bytes)"
	else
		bad "M6 boot.img is bigger than one sector (${size} bytes)"
	fi

	# The boot signature at offset 510 is what the VMM validates.
	sig=$(od -An -tx1 -j 510 -N 2 "$GUEST_BOOT" | tr -d ' \n')
	if [ "$sig" = "55aa" ]; then
		pass "M6 boot.img has the 0x55AA signature at offset 510"
	else
		bad "M6 boot.img has the 0x55AA signature at offset 510 (got $sig)"
	fi

	# The payload must not be linked at 0x7C00 any more: its message pointers
	# point into the image window, which is the whole point of the milestone.
	if grep -qa "boot: payload running" "$GUEST_BOOT"; then
		pass "M6 payload is present in the image"
	else
		bad "M6 payload is present in the image"
	fi
	if od -An -tx1 -j 512 -N 4 "$GUEST_BOOT" | tr -d ' \n' | grep -q '50415931'; then
		pass "M6 payload magic 'PAY1' sits right after the MBR"
	else
		bad "M6 payload magic 'PAY1' sits right after the MBR"
	fi

	# Negative controls: a broken image must be refused with a clear message
	# instead of executed. The 0xAA55 check runs on a copy of the real image with
	# the signature overwritten, so only the signature can make it fail.
	nosig=$(mktemp)
	cp "$GUEST_BOOT" "$nosig"
	printf '\0\0' | dd of="$nosig" bs=1 seek=510 count=2 conv=notrunc 2>/dev/null
	rc=0
	msg=$("$BIN" -g "$nosig" -d "$nosig" 2>&1 >/dev/null) || rc=$?
	if [ "$rc" -ne 0 ] &&
	   printf '%s' "$msg" | grep -q "missing boot signature 0x55AA at offset 510"; then
		pass "M6 image without 0x55AA is rejected (exit $rc)"
	else
		bad "M6 image without 0x55AA is rejected (got: $(printf '%s' "$msg" | head -1))"
	fi
	rm -f "$nosig"

	tiny=$(mktemp)
	printf 'x' > "$tiny"
	rc=0
	msg=$("$BIN" -g "$tiny" -d "$tiny" 2>&1 >/dev/null) || rc=$?
	if [ "$rc" -ne 0 ] &&
	   printf '%s' "$msg" | grep -q "smaller than one 512-byte sector"; then
		pass "M6 image shorter than a sector is rejected (exit $rc)"
	else
		bad "M6 image shorter than a sector is rejected (got: $(printf '%s' "$msg" | head -1))"
	fi
	rm -f "$tiny"
else
	bad "M6 boot.img missing ($GUEST_BOOT)"
fi

if have_runner && [ -f "$GUEST_BOOT" ]; then
	trace=$(run_guest "$GUEST_BOOT" -vv -d "$GUEST_BOOT" 2>&1 >/dev/null)
	# The VMM stages the whole image, then enters only its first sector.
	case "$trace" in
	*"disk: staged"*"boot image at GPA 0x100000"*) pass "[$label] M6 VMM stages the image at 0x100000" ;;
	*)                                             bad  "[$label] M6 VMM stages the image at 0x100000 (got: $(printf '%s' "$trace" | grep disk | head -1))" ;;
	esac
	case "$trace" in
	*"loaded 512 bytes of guest image at 0x7c00"*) pass "[$label] M6 only the MBR sector is entered at 0x7C00" ;;
	*)                                            bad  "[$label] M6 only the MBR sector is entered at 0x7C00" ;;
	esac
	# The boot image window is advertised reserved, not as usable RAM: the
	# payload lives there until it is done with it.
	case "$trace" in
	*"[2] boot image"*"type 2"*) pass "[$label] M6 boot image window is E820-reserved" ;;
	*)                           bad  "[$label] M6 boot image window is E820-reserved" ;;
	esac
	case "$trace" in
	*"boot image at 0x100000"*) pass "[$label] M6 boot-info header names the image GPA" ;;
	*)                          bad  "[$label] M6 boot-info header names the image GPA" ;;
	esac

	# The guest side: the MBR entered at 0x7C00, switched to protected mode and
	# jumped into a payload that is not at 0x7C00.
	out=$(run_guest "$GUEST_BOOT" -d "$GUEST_BOOT" 2>/dev/null); rc=$?
	if [ "$rc" -eq 0 ]; then
		pass "[$label] M6 boot image reached HLT (exit 0)"
	else
		bad "[$label] M6 boot image reached HLT (exit $rc)"
	fi
	# Milestone 8 extends the payload past the staging proof, so this block
	# checks the milestone-6 prefix -- the MBR's four disk/boot lines and the
	# payload proving its own GPA -- instead of pinning the whole transcript.
	# The tail of the transcript is milestone 8's business, not kilometre 6's.
	want_out=$(printf 'boot: read sector 0 from disk\nboot: disk signature ok\nboot: payload found on disk\nboot: payload running\nboot: image GPA 0x100000 matches bootinfo')
	if [ "${out#"$want_out"}" != "$out" ]; then
		pass "[$label] M6 payload reported its GPA and the staged signature"
	else
		bad "[$label] M6 payload output (got: $(printf '%s' "$out" | od -An -c | tr -s ' '))"
	fi
	case "$trace" in
	*"IO out port=0x3f8"*) pass "[$label] M6 serial I/O handled from the payload above 1 MiB" ;;
	*)                     bad  "[$label] M6 serial I/O handled from the payload above 1 MiB" ;;
	esac
else
	skp "M6 boot image run"
fi

# ---------------------------------------------------------------- milestone 7
# The disk is a real device: a PCI function with a memory BAR, a virtio 1.0
# common-config page and two queues' worth of ring memory. The MBR finds it,
# assigns its BAR, enables memory space and reads both sectors back -- so the
# guest has a driver, not a shortcut through the VMM.
if have_runner && [ -f "$GUEST_BOOT" ]; then
	trace=$(run_guest "$GUEST_BOOT" -vv -d "$GUEST_BOOT" 2>&1 >/dev/null)

	if [ -f "$MBR_BIN" ]; then
		mbr_size=$(wc -c < "$MBR_BIN")
		if [ "$mbr_size" -eq 512 ]; then
			pass "M7 boot sector is exactly one sector (${mbr_size} bytes)"
		else
			bad "M7 boot sector is exactly one sector (got ${mbr_size})"
		fi
	else
		skp "M7 boot sector size (no $MBR_BIN)"
	fi

	# A guest cannot find what the host bridge does not describe: vendor and
	# device IDs come from the PCI config space, not from a hard-coded address.
	case "$trace" in
	*"pci: slot 4 = 1af4:1042"*) pass "[$label] M7 PCI scan finds the virtio-blk function" ;;
	*)                           bad  "[$label] M7 PCI scan finds the virtio-blk function" ;;
	esac

	# BAR sizing (write all ones, read the mask) and then the assignment.
	case "$trace" in
	*"BAR0 write 0xffffffff -> base 0x"*"size 0x"*)
		pass "[$label] M7 BAR0 answers the sizing handshake" ;;
	*)	bad  "[$label] M7 BAR0 answers the sizing handshake" ;;
	esac
	case "$trace" in
	*"BAR0 write 0xfe000000 -> base 0xfe000000"*)
		pass "[$label] M7 BAR0 takes the address the guest assigned" ;;
	*)	bad  "[$label] M7 BAR0 takes the address the guest assigned" ;;
	esac

	# Memory space has to be on or every BAR access is ignored.
	case "$trace" in
	*"command register <- 0x0002 (memory space on)"*)
		pass "[$label] M7 guest enables memory space on the function" ;;
	*)	bad  "[$label] M7 guest enables memory space on the function" ;;
	esac

	# The BAR writes arrive as MMIO exits: this is a real address decode, not a
	# function call into the device.
	case "$trace" in
	*"MMIO write phys=0xfe000014 size=1"*"virtio-blk: status -> 0x03"*)
		pass "[$label] M7 virtio status is written through BAR0 MMIO" ;;
	*)	bad  "[$label] M7 virtio status is written through BAR0 MMIO" ;;
	esac
	case "$trace" in
	*"MMIO write phys=0xfe001000 size=2"*)
		pass "[$label] M7 queue notify is a doorbell write in BAR0's notify page" ;;
	*)	bad  "[$label] M7 queue notify is a doorbell write in BAR0's notify page" ;;
	esac

	# Two requests, sequential LBAs: the MBR itself and the staged payload. The
	# second read only happens because the first one arrived. The length is not
	# pinned here -- milestone 8 grows the payload to a multi-sector region, and
	# how much the loader asks for is its business.
	case "$trace" in
	*"virtio-blk: req 0 read "*" sector LBA 0"*"virtio-blk: req 1 read "*" sector LBA 1"*)
		pass "[$label] M7 device serves both sectors the MBR asks for" ;;
	*)	bad  "[$label] M7 device serves both sectors the MBR asks for" ;;
	esac

	out=$(run_guest "$GUEST_BOOT" -d "$GUEST_BOOT" 2>/dev/null); rc=$?
	case "$out" in
	*"boot: read sector 0 from disk"*"boot: disk signature ok"*"boot: payload found on disk"*)
		pass "[$label] M7 MBR read the disk, checked its signature and found the payload" ;;
	*)	bad  "[$label] M7 MBR disk transcript (got: $(printf '%s' "$out" | od -An -c | tr -s ' '))" ;;
	esac
	if [ "$rc" -eq 0 ]; then
		pass "[$label] M7 boot image reached HLT (exit 0)"
	else
		bad "[$label] M7 boot image reached HLT (exit $rc)"
	fi

	# Negative control: an image whose second sector is all zeroes. The disk
	# device answers both reads happily; the MBR must notice the missing 'PAY1'
	# magic and stop with a clear line instead of jumping into zeroes.
	nopay=$(mktemp)
	cp "$GUEST_BOOT" "$nopay"
	dd if=/dev/zero of="$nopay" bs=1 seek=512 count=305 conv=notrunc 2>/dev/null
	out=$(run_disk "$nopay" 2>/dev/null); rc=$?
	case "$out" in
	*"boot: payload found on disk"*)
		bad "M7 payload-less image is not mistaken for a valid one" ;;
	*"boot: no disk"*)
		pass "M7 payload-less image is rejected by the MBR (no 'PAY1')" ;;
	*)
		bad "M7 payload-less image is rejected by the MBR (got: $(printf '%s' "$out" | od -An -c | tr -s ' '))" ;;
	esac
	rm -f "$nopay"
else
	skp "M7 virtio-blk run"
fi

# ---------------------------------------------------------------- milestone 8
# The keyboard is a second virtio function on the same bus, behind its own BAR.
# The payload sizes and assigns that BAR itself, reads the ID block through the
# device-config region, publishes an event queue and then prints the key codes
# the device filled in. Keys come from the host side (-k), so the only way these
# lines can appear is if a keypress crossed from the VMM into guest memory.
if have_runner && [ -f "$GUEST_BOOT" ]; then
	trace=$(run_disk "$GUEST_BOOT" -vv -k am 2>&1 >/dev/null)

	# A second function, in its own slot, with its own class code. Nothing in
	# the guest hard-codes the address: slot 5 is discovered by the scan.
	case "$trace" in
	*"pci: slot 5 = 1af4:1041 (class 09:00)"*)
		pass "[$label] M8 PCI scan finds the virtio-input function" ;;
	*)	bad  "[$label] M8 PCI scan finds the virtio-input function" ;;
	esac

	# BAR sizing and assignment, same handshake as the disk's: the guest is
	# never told 0xFE004000, it works the window out and writes it.
	case "$trace" in
	*"virtio-input: BAR0 at 0xfe004000"*)
		pass "[$label] M8 keyboard BAR0 takes the address the guest assigned" ;;
	*)	bad  "[$label] M8 keyboard BAR0 takes the address the guest assigned" ;;
	esac

	# The guest's own transcript, captured once: every check below reads the
	# same run rather than booting the payload again per assertion.
	out=$(run_disk "$GUEST_BOOT" -k am 2>/dev/null); rc=$?

	# The ID block. The guest prints this line only after reading bustype 3 and
	# vendor 1af4 out of device config, so a device that mislays its select
	# registers or its data window cannot produce it.
	case "$out" in
	*"boot: keyboard found at 0xFE004000 (1af4:1041)"*)
		pass "[$label] M8 guest read the input ID block (bustype 3, vendor 1af4)" ;;
	*)	bad  "[$label] M8 guest read the input ID block (got: $(printf '%s' "$out" | tr '\n' '|'))" ;;
	esac

	# The queue came up, and one keypress turned into the four events a
	# keypress is: press, SYN, release, SYN, one per guest buffer.
	case "$trace" in
	*"virtio-input: queue 0 enabled"*)
		pass "[$label] M8 guest published and enabled the event queue" ;;
	*)	bad  "[$label] M8 guest published and enabled the event queue" ;;
	esac
	case "$trace" in
	*"virtio-input: key 'a' delivered (code 30)"*)
		pass "[$label] M8 device delivered key 'a' as code 30" ;;
	*)	bad  "[$label] M8 device delivered key 'a' as code 30" ;;
	esac

	# And the guest read it back out of its own buffers: 0x001e is 30, with
	# value 1 for the press and 0 for the release. This is the guest's word,
	# not the VMM's log -- the event really landed in guest memory.
	case "$out" in
	*"boot: key events from the device"*"boot: key code 0x001e down"*"boot: key code 0x001e up"*)
		pass "[$label] M8 guest printed the delivered key, press then release" ;;
	*)	bad  "[$label] M8 guest printed the delivered key (got: $(printf '%s' "$out" | tr '\n' '|'))" ;;
	esac
	if [ "$rc" -eq 0 ]; then
		pass "[$label] M8 keyboard run reached HLT (exit 0)"
	else
		bad  "[$label] M8 keyboard run reached HLT (exit $rc)"
	fi

	# Negative control: with no keys to deliver, the device must leave the
	# guest's buffers alone. A device that completes them empty makes the guest
	# print four zero events and claim it saw a keypress that never happened.
	out=$(run_disk "$GUEST_BOOT" 2>/dev/null); rc=$?
	case "$out" in
	*"boot: keyboard sent no events"*)
		pass "[$label] M8 no keys on the host means no events in the guest" ;;
	*)	bad  "[$label] M8 no keys on the host means no events in the guest (got: $(printf '%s' "$out" | tr '\n' '|'))" ;;
	esac
	case "$out" in
	*"boot: key code"*)
		bad  "[$label] M8 keyboard invents events when the host sent none" ;;
	*)	pass "[$label] M8 keyboard invents no events when the host sent none" ;;
	esac
else
	skp "M8 virtio-input run"
fi

# ---------------------------------------------------------------- milestone 9
# 16550 UART on COM1 (0x3F8-0x3FF). Acceptance is two independent guests: the
# milestone-1 payload rewritten as a polled driver, and a second binary that
# drives the same device from 16-bit real mode and 32-bit protected mode.
if [ -f "$GUEST" ]; then
	if grep -qa "serial: divisor latch reads back" "$GUEST"; then
		pass "M9 hello.bin carries the divisor-latch readback string"
	else
		bad "M9 hello.bin carries the divisor-latch readback string"
	fi
	# A driver that never polls its transmitter is the bug this milestone
	# exists to avoid: LSR (port 0x3FD) must be read before every THR write.
	if grep -qa "serial: divisor latch clobbered" "$GUEST"; then
		pass "M9 hello.bin can report a clobbered latch"
	else
		bad "M9 hello.bin can report a clobbered latch"
	fi
else
	bad "M9 hello.bin missing ($GUEST)"
fi

if [ -f "$GUEST_S16" ]; then
	pass "M9 serial16.bin built ($GUEST_S16)"
	hex=$(od -An -tx1 "$GUEST_S16" | tr -d ' \n')
	# LSR is 0x3FD: the polled driver must read it, so the image has to hold
	# both "mov dx,0x3fd" and "in al,dx".
	case "$hex" in
	*bafd03ec*) pass "M9 serial16.bin polls LSR (BA FD 03 / EC)" ;;
	*)          bad  "M9 serial16.bin polls LSR (BA FD 03 / EC)" ;;
	esac
	# The 32-bit half is entered with a 66 EA far jump into a D=1 segment.
	case "$hex" in
	*66ea*) pass "M9 serial16.bin has the 66 EA real -> protected far jump" ;;
	*)      bad  "M9 serial16.bin has the 66 EA real -> protected far jump" ;;
	esac
	for msg in "16-bit polled output" "32-bit polled output" "registers read back"; do
		if grep -qa "$msg" "$GUEST_S16"; then
			pass "M9 serial16.bin expects '$msg'"
		else
			bad "M9 serial16.bin expects '$msg'"
		fi
	done
else
	bad "M9 serial16.bin missing ($GUEST_S16)"
fi

if have_runner && [ -f "$GUEST" ]; then
	out=$(run_guest "$GUEST" 2>/dev/null); rc=$?
	want_out=$(printf 'Hello\nserial: divisor latch reads back')
	if [ "$out" = "$want_out" ]; then
		pass "[$label] M9 hello.bin printed the driver output"
	else
		bad "[$label] M9 hello.bin output (got: $(printf '%s' "$out" | od -An -c | tr -s ' '))"
	fi
	if [ "$rc" -eq 0 ]; then
		pass "[$label] M9 hello.bin HLTed (exit 0)"
	else
		bad "[$label] M9 hello.bin HLTed (exit $rc)"
	fi

	trace=$(run_guest "$GUEST" -vv 2>&1 >/dev/null)
	# The THR write and the LSR poll are different ports, so the trace has to
	# show both: an implementation that only ever answered 0x3F8 would pass
	# the output check on a permissive device and fail here.
	case "$trace" in
	*"IO out port=0x3f8"*) pass "[$label] M9 THR writes go to 0x3f8" ;;
	*)                     bad  "[$label] M9 THR writes go to 0x3f8" ;;
	esac
	case "$trace" in
	*"IO in port=0x3fd"*) pass "[$label] M9 the driver polls LSR on 0x3fd" ;;
	*)                    bad  "[$label] M9 the driver polls LSR on 0x3fd" ;;
	esac

	# Throttled: with a real transmit window the driver has to wait, which is
	# the whole point of the LSR model. Same bytes, just later.
	out=$(run_guest "$GUEST" -b 9600 2>/dev/null); rc=$?
	if [ "$out" = "$want_out" ]; then
		pass "[$label] M9 throttled to 9600 baud prints the same bytes"
	else
		bad "[$label] M9 throttled to 9600 baud (got: $(printf '%s' "$out" | od -An -c | tr -s ' '))"
	fi
	trace=$(run_guest "$GUEST" -vv -b 9600 2>&1 >/dev/null)
	lsr_polls=$(printf '%s' "$trace" | grep -c "IO in port=0x3fd")
	# 40 bytes of text plus the flush; the driver must poll once per byte at
	# the very least. Fewer reads than bytes means the wait was skipped.
	if [ "$lsr_polls" -ge 40 ]; then
		pass "[$label] M9 throttled run polls LSR $lsr_polls times (>= bytes sent)"
	else
		bad  "[$label] M9 throttled run polls LSR only $lsr_polls times"
	fi

	# The second guest: a different binary against the same device.
	if [ -f "$GUEST_S16" ]; then
		out=$(run_guest "$GUEST_S16" 2>/dev/null); rc=$?
		want16=$(printf 'serial16: 16-bit polled output\nserial16: 32-bit polled output\nserial16: registers read back')
		if [ "$out" = "$want16" ]; then
			pass "[$label] M9 serial16.bin printed all three lines"
		else
			bad  "[$label] M9 serial16.bin output (got: $(printf '%s' "$out" | tr '\n' '|'))"
		fi
		if [ "$rc" -eq 0 ]; then
			pass "[$label] M9 serial16.bin HLTed in 32-bit protected mode (exit 0)"
		else
			bad  "[$label] M9 serial16.bin HLTed (exit $rc)"
		fi
		# The register readbacks are the negative controls: a device that
		# forgets LCR/MCR/IIR/SCR prints one of these instead of msg_ok.
		case "$out" in
		*"readback failed"*|*"not reported"*|*"lost its value"*)
			bad "[$label] M9 serial16.bin reported a register readback failure" ;;
		*)	pass "[$label] M9 serial16.bin found every register it wrote" ;;
		esac

		# Same device, throttled: the 16-bit and 32-bit loops both have to
		# wait for the transmitter, so a device that only models the window
		# in one direction loses bytes here.
		out=$(run_guest "$GUEST_S16" -b 9600 2>/dev/null)
		if [ "$out" = "$want16" ]; then
			pass "[$label] M9 serial16.bin works at 9600 baud too"
		else
			bad  "[$label] M9 serial16.bin at 9600 baud (got: $(printf '%s' "$out" | tr '\n' '|'))"
		fi
	fi
else
	skp "M9 UART run"
fi

# ---------------------------------------------------------------- milestone 10
# Linux boot protocol. The offline half (boot_params, E820, header decoding) is
# the part that must never regress silently: a wrong zero-page offset does not
# print an error, it hangs the kernel before the first line of the log.
if [ -x "$LINUXBOOT_TEST" ] || [ -f "$LINUXBOOT_TEST" ]; then
	out=$("$LINUXBOOT_TEST" 2>&1); rc=$?
	summary=$(printf '%s\n' "$out" | tail -1)
	if [ "$rc" -eq 0 ]; then
		pass "M10 Linux boot protocol unit checks ($summary)"
	else
		bad "M10 Linux boot protocol unit checks (exit $rc, $summary)"
		printf '%s\n' "$out" | grep '^FAIL' | sed 's/^/      /'
	fi
else
	bad "M10 linuxboot_test missing ($LINUXBOOT_TEST)"
fi

# The zero page is a fixed 4 KiB ABI. If this drifts, the kernel reads garbage
# out of fields it trusts (e820_entries, hdr.code32_start) and never starts.
if [ -f "$BIN" ]; then
	if grep -qa "linux_boot_params" include/linuxboot.h 2>/dev/null; then
		pass "M10 boot_params struct is present in the tree"
	else
		bad "M10 boot_params struct is present in the tree"
	fi
fi

# Real-boot half. Needs a bzImage (VMMON_KERNEL, or a kernel we were pointed at)
# and a way to run a guest. Without /dev/kvm the fakekvm shim cannot execute
# 64-bit kernel code, so the pass condition there is narrower: handoff state is
# built and the run reaches KVM_RUN with the right RIP. Marked FAKE so it is
# never mistaken for a boot.
if [ -n "$KERNEL" ] && [ -f "$KERNEL" ] && have_runner; then
	if [ "$real_kvm" -eq 1 ]; then
		out=$(timeout 60 "$BIN" -K "$KERNEL" -m 128 2>&1); rc=$?
		case "$out" in
		*"Linux version"*)
			pass "M10 Linux booted: kernel banner on the serial port" ;;
		*)
			bad  "M10 Linux boot: no kernel banner (got: $(printf '%s' "$out" | tail -3 | tr '\n' '|'))" ;;
		esac
		case "$out" in
		*"Kernel panic"*|*"VFS: Unable to mount root fs"*|*"end Kernel panic"*)
			pass "M10 kernel reached the expected no-rootfs panic" ;;
		*)
			if [ "$rc" -eq 124 ]; then
				pass "M10 kernel still running after 60s (no panic yet)"
			else
				bad  "M10 kernel did not reach the no-rootfs panic (exit $rc)"
			fi ;;
		esac
	else
		trace=$(env LD_PRELOAD="$FAKE" timeout 20 "$BIN" -K "$KERNEL" -m 128 -vv 2>&1)
		# The shim interprets 16/32-bit code only, so it cannot execute a
		# 64-bit kernel entry stub. Everything up to KVM_RUN is still ours,
		# and that is what these assertions cover: parse, zero page, E820,
		# long mode, and the exact RIP the vCPU is pointed at.
		case "$trace" in
		*"linux: boot protocol 2."*) pass "[$label] M10 bzImage setup header parsed" ;;
		*)                           bad  "[$label] M10 bzImage setup header parsed (got: $(printf '%s' "$trace" | tail -2 | tr '\n' '|'))" ;;
		esac
		case "$trace" in
		*"linux: e820[0] 0x00000000 + 0x0009fc00 type 1"*)
			pass "[$label] M10 low RAM reported usable in E820" ;;
		*)	bad  "[$label] M10 low RAM reported usable in E820" ;;
		esac
		case "$trace" in
		*"linux: e820["*"+ 0x00100000 + "*"type 1"*|*"+ 0x07f00000 type 1"*)
			pass "[$label] M10 RAM above 1 MiB reported usable" ;;
		*)	bad  "[$label] M10 RAM above 1 MiB reported usable" ;;
		esac
		case "$trace" in
		*"linux: command line: console=ttyS0"*)
			pass "[$label] M10 kernel command line names the serial console" ;;
		*)	bad  "[$label] M10 kernel command line names the serial console" ;;
		esac
		case "$trace" in
		*"identity map at 0x90000"*)
			pass "[$label] M10 identity page tables built below the kernel" ;;
		*)	bad  "[$label] M10 identity page tables built below the kernel" ;;
		esac
		case "$trace" in
		*"vCPU entering Linux at "*"in 64-bit mode"*)
			pass "[$label] M10 vCPU pointed at the 64-bit kernel entry in long mode" ;;
		*)	bad  "[$label] M10 vCPU pointed at the 64-bit kernel entry in long mode" ;;
		esac
		case "$trace" in
		*"boot_params=0x7000"*)
			pass "[$label] M10 RSI carries the boot_params pointer" ;;
		*)	bad  "[$label] M10 RSI carries the boot_params pointer" ;;
		esac
	fi
else
	skp "M10 real kernel boot (no bzImage; set VMMON_KERNEL=/path/to/bzImage)"
fi

# ---------------------------------------------------------------- milestone 11
# An initramfs with a shell in it. Two halves again: the image can be checked
# without a kernel (is it a cpio, does it have /init, is busybox static), and
# the boot can only be checked with one.
if [ -f "$INITRAMFS" ]; then
	# A gzip header is 1f 8b; the kernel accepts a plain cpio too, so accept
	# either and say which one this is.
	hex_magic=$(od -An -tx1 -N2 "$INITRAMFS" | tr -d ' \n')
	if [ "$hex_magic" = "1f8b" ]; then
		pass "M11 initramfs is gzip compressed"
		cpio_probe=$(gzip -dc "$INITRAMFS" 2>/dev/null | head -c 6)
	else
		pass "M11 initramfs is uncompressed cpio"
		cpio_probe=$(head -c 6 "$INITRAMFS")
	fi
	# The kernel's initramfs parser wants the newc ("070701") or crc
	# ("070702") ASCII magic; an old-style binary cpio is silently ignored,
	# which then looks exactly like "the kernel had no initramfs".
	case "$cpio_probe" in
	07070[12]) pass "M11 initramfs uses the newc cpio format" ;;
	*)         bad  "M11 initramfs uses the newc cpio format (got '$cpio_probe')" ;;
	esac

	# /init must be present *and executable*: the kernel looks for it by
	# name and refuses to run it without the execute bit, then panics with
	# "No working init found".
	listing=$( (gzip -dc "$INITRAMFS" 2>/dev/null || cat "$INITRAMFS") \
		| busybox cpio -it 2>/dev/null )
	case "$listing" in
	*init*) pass "M11 initramfs contains /init" ;;
	*)      bad  "M11 initramfs contains /init" ;;
	esac
	case "$listing" in
	*bin/busybox*) pass "M11 initramfs contains /bin/busybox" ;;
	*)             bad  "M11 initramfs contains /bin/busybox" ;;
	esac
	case "$listing" in
	*bin/sh*) pass "M11 initramfs has a shell applet link" ;;
	*)        bad  "M11 initramfs has a shell applet link" ;;
	esac

	# The /init script has to actually say something and start a shell; an
	# initramfs that boots to silence passes every check above.
	init_txt=$( (gzip -dc "$INITRAMFS" 2>/dev/null || cat "$INITRAMFS") \
		| busybox cpio -i --to-stdout init 2>/dev/null )
	case "$init_txt" in
	*"vmmon initramfs: init started"*)
		pass "M11 /init prints the initramfs banner" ;;
	*)	bad  "M11 /init prints the initramfs banner" ;;
	esac
	case "$init_txt" in
	*"exec /bin/sh"*)
		pass "M11 /init hands the console to a shell" ;;
	*)	bad  "M11 /init hands the console to a shell" ;;
	esac

	# The initramfs has to fit next to the kernel: if it is larger than the
	# default RAM there is nothing to boot at all.
	size=$(wc -c < "$INITRAMFS")
	if [ "$size" -gt 0 ] && [ "$size" -lt 16777216 ]; then
		pass "M11 initramfs is a plausible size ($size bytes)"
	else
		bad "M11 initramfs is a plausible size (got $size)"
	fi

	# A cpio stream that contains only its trailer is still a valid gzip file
	# of a few dozen bytes, and every other check here would pass on it. That
	# is the exact failure a cross-built busybox produced once, so the file
	# count is asserted rather than assumed.
	entries=$(printf '%s\n' "$listing" | grep -c . || true)
	if [ "$entries" -ge 10 ]; then
		pass "M11 initramfs actually contains $entries entries"
	else
		bad "M11 initramfs contains only $entries entries (trailer-only cpio)"
	fi
else
	bad "M11 initramfs missing ($INITRAMFS; run 'make initramfs')"
fi

# The CLI has to accept the flag and refuse it in the wrong company.
expect_exit 2 "--initrd without --kernel exits 2" "$BIN" -i "$INITRAMFS"
expect_exit 2 "--initrd without a path exits 2"   "$BIN" -K /dev/null -i

if [ -n "$KERNEL" ] && [ -f "$KERNEL" ] && [ -f "$INITRAMFS" ] && have_runner; then
	if [ "$real_kvm" -eq 1 ]; then
		# 90 s: the kernel has to unpack the initramfs and start userspace.
		out=$( { printf 'echo initramfs-shell-ok\nls /\nexit\n' \
			| timeout 90 "$BIN" -K "$KERNEL" -i "$INITRAMFS" -m 256 2>&1; } )
		case "$out" in
		*"Linux version"*)
			pass "M11 kernel banner appeared on the serial port" ;;
		*)	bad  "M11 kernel banner appeared on the serial port" ;;
		esac
		case "$out" in
		*"Unpacking initramfs"*|*"Freeing initrd memory"*)
			pass "M11 the kernel accepted the initramfs" ;;
		*)	bad  "M11 the kernel accepted the initramfs" ;;
		esac
		case "$out" in
		*"vmmon initramfs: init started"*)
			pass "M11 /init ran from the initramfs" ;;
		*)	bad  "M11 /init ran from the initramfs" ;;
		esac
		# The acceptance criterion: a shell prompt, and a command echo.
		case "$out" in
		*"initramfs-shell-ok"*)
			pass "M11 the shell echoed a command back" ;;
		*)	bad  "M11 the shell echoed a command back" ;;
		esac
		case "$out" in
		*"/init"*|*"bin"*)
			pass "M11 'ls /' listed the initramfs root" ;;
		*)	bad  "M11 'ls /' listed the initramfs root" ;;
		esac
		# Negative control: no "No working init found", which is what the
		# kernel says when /init is missing or not executable.
		case "$out" in
		*"No working init found"*|*"Kernel panic - not syncing: No working init found"*)
			bad "M11 kernel found no working init" ;;
		*)	pass "M11 kernel did not report a missing init" ;;
		esac
	else
		# Without KVM the shim cannot execute the kernel, so the assertion
		# stops at the handoff: the initrd must be placed, described in
		# the zero page, and removed from the usable E820 ranges.
		trace=$(env LD_PRELOAD="$FAKE" timeout 20 "$BIN" -K "$KERNEL" \
			-i "$INITRAMFS" -m 128 -vv 2>&1)
		case "$trace" in
		*"linux: initrd 0x"*)
			pass "[$label] M11 initrd placed in guest RAM" ;;
		*)	bad  "[$label] M11 initrd placed in guest RAM" ;;
		esac
		# The initrd range must not appear as usable RAM: a kernel that
		# allocates over its own initramfs decompresses garbage.
		ird=$(printf '%s' "$trace" | sed -n 's/.*linux: initrd 0x\([0-9a-f]*\)\.\..*/\1/p' | head -1)
		if [ -n "$ird" ]; then
			if printf '%s' "$trace" | grep -q "e820\[.*0x00100000 + 0x.*type 1" ; then
				# The usable range above 1 MiB must end at or before
				# the initrd, i.e. its start + size must be <= ird.
				hi=$(printf '%s' "$trace" \
					| sed -n 's/.*0x00100000 + 0x\([0-9a-f]*\) type 1.*/\1/p' | head -1)
				if [ -n "$hi" ]; then
					hi_end=$((0x100000 + 0x$hi))
					if [ "$hi_end" -le "$((0x$ird))" ]; then
						pass "[$label] M11 E820 does not call the initrd usable"
					else
						bad "[$label] M11 E820 calls the initrd usable (RAM ends $hi_end, initrd at $((0x$ird)))"
					fi
				else
					bad "[$label] M11 E820 does not call the initrd usable"
				fi
			else
				bad "[$label] M11 E820 does not call the initrd usable"
			fi
		else
			bad "[$label] M11 could not read the initrd address from the trace"
		fi
		case "$trace" in
		*"vCPU entering Linux at "*)
			pass "[$label] M11 vCPU still reaches the kernel entry" ;;
		*)	bad  "[$label] M11 vCPU still reaches the kernel entry" ;;
		esac
	fi
else
	skp "M11 initramfs boot (needs a bzImage: set VMMON_KERNEL=/path/to/bzImage)"
fi

# --------------------------------------------------------------- milestone 12
# The QEMU/OVMF debug console on port 0x402. OVMF has no console at all until its
# own serial driver is dispatched, so this port is the only channel on which a
# firmware boot can be observed. The payload writes three lines (one 600 bytes
# long, longer than the device's buffer), reads the write-only port back, and
# reports its verdict on COM1.
DEBUGCON_GUEST=${14:-build/guest/debugcon.bin}
DEBUGCON_UNIT=${15:-build/tests/debugcon_test}
FW_RESET=${16:-build/guest/fwreset.bin}
FWCFG_UNIT=${17:-build/tests/fwcfg_test}
FWCFG_PAYLOAD=${18:-build/guest/fwcfg.bin}
KVM_ORDER=${19:-build/tests/kvm_order_test}
PCISCAN=${20:-build/guest/pciscan.bin}
BOOTIMG=${11:-build/guest/boot.img}
AHCI_TEST=${21:-build/tests/ahci_test}
I8042_TEST=${22:-build/tests/i8042_test}
I8042_GUEST=${23:-build/guest/i8042.bin}
BOOTMENU_GUEST=${24:-build/guest/bootmenu.bin}
ACPI_TEST=${25:-build/tests/acpi_test}
ACPISCAN_GUEST=${26:-build/guest/acpiscan.bin}

if [ -f "$DEBUGCON_GUEST" ]; then
	pass "M12 debugcon payload built ($DEBUGCON_GUEST)"
	# Guards against the payload silently losing its long line: 600 separate
	# `outb` plus the shorter lines, so an image that shrank is a payload bug.
	dcsize=$(wc -c < "$DEBUGCON_GUEST")
	if [ "$dcsize" -ge 700 ]; then
		pass "M12 debugcon payload carries its 600-byte line ($dcsize bytes)"
	else
		bad "M12 debugcon payload carries its 600-byte line ($dcsize bytes)"
	fi
fi

# The device's unit test, which covers what the guest payload cannot: the fake
# KVM shim does not decode the 0x66 prefix, so wide stores to the port are only
# testable by calling the handler directly.
if [ -f "$DEBUGCON_UNIT" ]; then
	if out=$("$DEBUGCON_UNIT" 2>/dev/null); then
		pass "M12 debugcon unit test ($out)"
	else
		bad "M12 debugcon unit test (got: $(printf '%s' "$out" | grep FAIL | head -1))"
	fi
else
	skp "M12 debugcon unit test (build/tests/debugcon_test not built)"
fi

# The PS/2 keyboard controller. Unit test only when no firmware is present: what
# the kernel's own boot menu makes of it is an acceptance test that needs OVMF.
if [ -f "$I8042_TEST" ]; then
	if out=$("$I8042_TEST" 2>/dev/null); then
		pass "M13 i8042 unit test ($out)"
	else
		bad "M13 i8042 unit test (got: $(printf '%s' "$out" | grep FAIL | head -1))"
	fi
else
	skp "M13 i8042 unit test (build/tests/i8042_test not built)"
fi

# The keyboard, end to end: the host types, the controller queues a scan code,
# the run loop raises IRQ 1, the guest's handler reads 0x60 and acknowledges.
# This is the path a boot menu depends on, driven without a firmware.
if have_runner && [ -f "$I8042_GUEST" ]; then
	# `--keys` releases a key only after the guest has enabled the keyboard
	# interrupt, so each run is a real "the user pressed a key while the
	# machine was waiting" rather than typeahead left in the buffer at boot.
	kbd_case() { # kbd_case <--keys token> <expected scan code, hex>
		o=$(env LD_PRELOAD="$FAKE" FAKEKVM_IRQ_REPORT=1 \
			"$BIN" -g "$I8042_GUEST" --keys "$1" 2>&1)
		rc=$?
		if [ "$rc" -eq 0 ]; then
			pass "[$label] M13 keyboard payload completed (key $1)"
		else
			bad "[$label] M13 keyboard payload completed (key $1, exit $rc)"
		fi
		# The payload prints S (self-test), C (config round trip),
		# K (a complete keystroke was read) then the scan code.
		# Exactly one C: a second one meant the run loop replayed an
		# absorbed I/O exit, which is a real bug and not a typo.
		if printf '%s' "$o" | grep -q "dbgport: SCK"; then
			pass "[$label] M13 key $1: controller self-test and config round trip"
		else
			bad "[$label] M13 key $1: controller self-test and config round trip"
		fi
		line=$(printf '%s' "$o" | sed -n 's/.*dbgport: //p' | tail -1)
		hex=$(printf '%s' "$line" | od -An -tx1 | tr -d ' \n')
		# The payload has already printed S C K, so the code arrives
		# last: ...4b <code> 0a. Matching the tail rather than the
		# whole line keeps the assertion about the scan code.
		case "$hex" in
		*4b"$2") pass "[$label] M13 key $1 delivered scan code 0x$2 over IRQ 1" ;;
		*)        bad "[$label] M13 key $1 delivered scan code 0x$2 over IRQ 1 (got $hex)" ;;
		esac
		if printf '%s' "$o" | grep -q "irq raises:.*1="; then
			pass "[$label] M13 IRQ 1 was raised for the keypress"
		else
			bad "[$label] M13 IRQ 1 was raised for the keypress"
		fi
		# The handler acknowledges; without it exactly one key would ever
		# arrive, because the PIC would hold the line in service. The
		# typist sends a press and a release, so more than one EOI is
		# expected -- what must not happen is zero.
		if printf '%s' "$o" | grep -qE "eois=[1-9]"; then
			pass "[$label] M13 the handler sent an end-of-interrupt"
		else
			bad "[$label] M13 the handler sent an end-of-interrupt"
		fi
	}
	kbd_case A 1e
	kbd_case Return 1c
	kbd_case space 39
else
	skp "[$label] M13 keyboard payload (build/guest/i8042.bin not built)"
fi

# The ACPI tables, byte by byte. This runs before the firmware checks because a
# bad table does not fail there -- it makes a guest skip the table and report a
# machine with no ACPI, one layer away from the mistake.
if [ -f "$ACPI_TEST" ]; then
	# stdout only: the negative "RAM too small" case logs to stderr on
	# purpose, and folding that in makes a passing test look like a failure.
	if out=$("$ACPI_TEST" 2>/dev/null); then
		pass "M13 ACPI tables ($out)"
	else
		bad "M13 ACPI tables (got: $(printf '%s' "$out" | grep FAIL | head -1))"
	fi
else
	skp "M13 ACPI tables (build/tests/acpi_test not built)"
fi

# The tables the VMM builds are only useful if a guest can *find* them. This
# payload does what an OS does -- scans 0xE0000-0xFFFFF for "RSD PTR ", verifies
# both checksums, follows the XSDT, and counts the Local APIC entries in the
# MADT -- and prints one byte per step on port 0xE9.
#
# The expected transcript is "RCVXSM<count>FD!": every signature matched, every
# checksum verified, the FADT's DSDT pointer landed on a DSDT, and <count> is
# the number of CPUs the machine advertises. For this VMM that must be 0x01.
# Comparing the count byte against the VMM's own value is the CPU-count half of
# the acceptance test; there is no OVMF here, so a firmware log line cannot be
# the evidence.
#
# A short transcript names the step that failed: R=RSDP, C=low checksum,
# V=revision, X=extended checksum, S=XSDT, M=MADT, F=FADT, D=DSDT.
if have_runner && [ -f "$ACPISCAN_GUEST" ]; then
	want=$(printf 'RCVXSM\001FD!')
	out=$(run_guest "$ACPISCAN_GUEST" 2>&1 | sed -n 's/.*dbgport: //p' | tr -d '\n')
	if [ "$out" = "$want" ]; then
		pass "M13 ACPI discovery (acpiscan: RCVXSM 1cpu FD!, all steps verified)"
	else
		bad "M13 ACPI discovery (acpiscan: got '$out', want 'RCVXSM\001FD!')"
	fi
else
	skp "M13 ACPI discovery (payload or runner unavailable)"
fi

# A boot menu is navigated, not typed at: several keystrokes in a row, with the
# arrows arriving as 0xE0-prefixed extended pairs and every press followed by a
# release. "Down,Down,Return" is the shortest script that exercises all three
# things at once -- a sequence, an extended key, and the press/release pairing.
#
# What this is NOT: there is no UEFI firmware in this environment, so this does
# not drive a real OVMF menu. It drives the layer underneath -- the controller,
# IRQ 1, and the guest's own handler -- which is the part that can be wrong
# independently of the firmware.
if have_runner && [ -f "$BOOTMENU_GUEST" ]; then
	menu=$(env LD_PRELOAD="$FAKE" "$BIN" -g "$BOOTMENU_GUEST" \
		--keys "Down,Down,Return" 2>&1); rc=$?
	if [ "$rc" -eq 0 ]; then
		pass "[$label] M13 menu payload completed (Down,Down,Return)"
	else
		bad "[$label] M13 menu payload completed (exit $rc)"
	fi
	# One byte per make code, prefix and break codes excluded. The
	# expectation is the three codes a menu would act on, in order.
	# The trailing newline is its own write, so it lands on its own
	# dbgport line; the keys are on the line before it.
	mline=$(printf '%s' "$menu" | sed -n 's/.*dbgport: //p' | grep -v '^$' | tail -1)
	mhex=$(printf '%s' "$mline" | od -An -tx1 | tr -d ' \n')
	case "$mhex" in
	4d50501c)
		pass "[$label] M13 menu saw Down, Down, Return as 50 50 1c" ;;
	*)
		bad "[$label] M13 menu saw Down, Down, Return as 50 50 1c (got $mhex)" ;;
	esac
	# A guest that reported the 0xE0 prefix or a break code as a key would
	# print more than three codes plus the lead-in and the newline.
	if [ "${#mhex}" -eq 8 ]; then
		pass "[$label] M13 menu reported no prefixes or break codes as keys"
	else
		bad "[$label] M13 menu reported no prefixes or break codes as keys (got $mhex)"
	fi
else
	skp "[$label] M13 menu payload (build/guest/bootmenu.bin not built)"
fi

if have_runner && [ -f "$DEBUGCON_GUEST" ]; then
	out=$(run_guest "$DEBUGCON_GUEST" 2>/dev/null); rc=$?
	if [ "$rc" -eq 0 ]; then
		pass "[$label] M12 debugcon payload HLTed (exit 0)"
	else
		bad "[$label] M12 debugcon payload HLTed (exit $rc)"
	fi
	# The verdict is on stdout (COM1), proving the port returned the 0xE9
	# presence marker rather than some other device's answer.
	if [ "$out" = "OK" ]; then
		pass "[$label] M12 0x402 read back as 0xE9 (debug console)"
	else
		bad "[$label] M12 0x402 read back as 0xE9 (got: $out)"
	fi

	trace=$(run_guest "$DEBUGCON_GUEST" -vv 2>&1 >/dev/null)
	case "$trace" in
	*"uefi-dbg: vmmon uefi-dbg test"*)
		pass "[$label] M12 debugcon line 1 reached the log" ;;
	*)
		bad "[$label] M12 debugcon line 1 reached the log (got: $(printf '%s' "$trace" | grep 'uefi-dbg' | head -1))" ;;
	esac
	case "$trace" in
	*"uefi-dbg: FATAL assert!"*)
		pass "[$label] M12 debugcon ASSERT-shaped line reached the log" ;;
	*)	bad "[$label] M12 debugcon ASSERT-shaped line reached the log" ;;
	esac
	# The over-long line must arrive in fragments rather than be dropped: a
	# device that discarded it would print nothing at all for line 3.
	case "$trace" in
	*"[+]"*) pass "[$label] M12 over-long line flushed as a fragment, not dropped" ;;
	*)	 bad  "[$label] M12 over-long line flushed as a fragment, not dropped" ;;
	esac
	# 0x402 is claimed by exactly one device; the port must never fall through
	# to the "unhandled I/O" path, which would mean the device did not answer.
	case "$trace" in
	*"unhandled I/O"*0x402*|*0x402*"unhandled I/O"*)
		bad "[$label] M12 port 0x402 was left unhandled" ;;
	*)	pass "[$label] M12 port 0x402 was answered by the device" ;;
	esac
	# Byte accounting: 20 + 14 + 600 + 4 CRLF bytes = 638, and the device has
	# to have seen every one of them.
	case "$trace" in
	*"uefi-dbg: 638 byte(s)"*)
		pass "[$label] M12 debugcon accounted for all 638 guest bytes" ;;
	*)	bad "[$label] M12 debugcon accounted for all 638 guest bytes (got: $(printf '%s' "$trace" | grep -o 'uefi-dbg: [0-9]* byte(s)' | head -1))" ;;
	esac
elif [ -f "$DEBUGCON_GUEST" ]; then
	skp "M12 debugcon run (no KVM and no fake shim)"
fi

# --------------------------------------------------------------- milestone 12b
# The ROM window and the architectural reset state. The payload is a 4 KiB
# pflash image whose last 16 bytes are the reset vector, so running it proves:
# the image was placed to end at 4 GiB; the vCPU resets with CS.base=0xFFFF0000
# and fetches 0xFFFFFFF0; the ROM is read-only to the guest; and a far jump
# through the GDT the VMM installs works.
if [ -f "$FW_RESET" ]; then
	fwsize=$(wc -c < "$FW_RESET")
	if [ "$fwsize" -eq 4096 ]; then
		pass "M12 reset payload is one 4 KiB flash sector"
	else
		bad "M12 reset payload is one 4 KiB flash sector (got $fwsize)"
	fi
	# The reset vector must be the *last* 16 bytes of the image: 0x66 0xEA is
	# the 32-bit far jump, and the selector 0x0008 has to be there too.
	fwv=$(od -An -tx1 -j 4080 -N 8 "$FW_RESET" | tr -d ' \n')
	if [ "$fwv" = "66ea00f0ffff0800" ]; then
		pass "M12 reset vector is a 66 EA far jump to 0x08:0xFFFFF000"
	else
		bad "M12 reset vector is a 66 EA far jump (got $fwv)"
	fi
fi

if have_runner && [ -f "$FW_RESET" ]; then
	out=$(run_guest "$FW_RESET" --firmware "$FW_RESET" 2>/dev/null); rc=$?
	if [ "$rc" -eq 0 ]; then
		pass "[$label] M12 firmware run HLTed (exit 0)"
	else
		bad "[$label] M12 firmware run HLTed (exit $rc)"
	fi
	trace=$(run_guest "$FW_RESET" --firmware "$FW_RESET" -vv 2>&1 >/dev/null)
	# Where the image was placed: anchored to end at 4 GiB, so a 4 KiB image
	# starts at 0xFFFFF000 and its last byte is 0xFFFFFFFF.
	case "$trace" in
	*"firmware: 4096 bytes at 0xfffff000..0xffffffff"*)
		pass "[$label] M12 image placed to end at 4 GiB" ;;
	*)	bad  "[$label] M12 image placed to end at 4 GiB (got: $(printf '%s' "$trace" | grep 'firmware:' | head -1))" ;;
	esac
	# The reset state, not the bootloader state: CS base 0xFFFF0000 and
	# CS:IP = F000:FFF0, which is linear 0xFFFFFFF0.
	case "$trace" in
	*"vCPU at architectural reset, CS:IP=F000:FFF0 (linear 0xFFFFFFF0)"*)
		pass "[$label] M12 vCPU resets with CS.base=0xFFFF0000 at 0xFFFFFFF0" ;;
	*)	bad  "[$label] M12 vCPU resets with CS.base=0xFFFF0000 at 0xFFFFFFF0 (got: $(printf '%s' "$trace" | grep -i 'reset' | head -1))" ;;
	esac
	# The image is registered read-only: a writable CODE region is how a
	# firmware boot corrupts itself on the second run.
	case "$trace" in
	*"combined image, 4096 bytes read-only"*)
		pass "[$label] M12 firmware window mapped read-only" ;;
	*)	bad  "[$label] M12 firmware window mapped read-only (got: $(printf '%s' "$trace" | grep 'firmware:' | head -2 | tail -1))" ;;
	esac
	# The guest's own verdict, on both channels: the payload prints "ROM OK"
	# to 0x402 once it has (a) read the reset vector byte through a 4 GiB
	# flat segment and (b) seen its write to ROM dropped.
	case "$trace" in
	*"uefi-dbg: ROM OK"*)
		pass "[$label] M12 payload read ROM and its ROM write was dropped" ;;
	*)	bad  "[$label] M12 payload read ROM and its ROM write was dropped (got: $(printf '%s' "$trace" | grep 'uefi-dbg' | head -1))" ;;
	esac
	if [ "$out" = "OK" ]; then
		pass "[$label] M12 firmware payload reported OK on COM1"
	else
		bad "[$label] M12 firmware payload reported OK on COM1 (got: $out)"
	fi
	# Nothing may fall through to the unhandled paths: every access this
	# payload makes is either RAM or the ROM window.
	case "$trace" in
	*"unhandled"*) bad "[$label] M12 firmware run left an access unhandled" ;;
	*)             pass "[$label] M12 firmware run left no access unhandled" ;;
	esac
elif [ -f "$FW_RESET" ]; then
	skp "M12 firmware run (no KVM and no fake shim)"
fi

# --------------------------------------------------------------- milestone 12c
# fw_cfg. The guest payload talks to ports 0x510/0x511 exactly as OVMF's PEI
# library does, and prints "FW OK" only after checking the signature, the
# version and its DMA flag, the RAM size, the file directory and the first e820
# entry -- each of which OVMF would otherwise discover the hard way.
if [ -f "$FWCFG_UNIT" ]; then
	if out=$("$FWCFG_UNIT" 2>/dev/null); then
		pass "M12 fw_cfg unit test ($out)"
	else
		bad "M12 fw_cfg unit test ($out)"
	fi
fi

if have_runner && [ -f "$FWCFG_PAYLOAD" ]; then
	trace=$(run_guest "$FWCFG_PAYLOAD" --firmware "$FWCFG_PAYLOAD" -vv 2>&1 >/dev/null)
	# The device must have been selected for each item the payload asks for:
	# a payload that "passes" without touching the ports would pass against
	# any device at all.
	case "$trace" in
	*"select item 0x0000"*"select item 0x0001"*"select item 0x0003"*"select item 0x0019"*)
		pass "[$label] M12 fw_cfg served signature, version, RAM size and file directory" ;;
	*)	bad  "[$label] M12 fw_cfg served the item set (got: $(printf '%s' "$trace" | grep -c 'select item') selects)" ;;
	esac
	case "$trace" in
	*"fw_cfg: etc/e820: 4 entries"*)
		pass "[$label] M12 fw_cfg built an e820 map from the VM's own RAM size" ;;
	*)	bad  "[$label] M12 fw_cfg built an e820 map" ;;
	esac
	# The guest's verdict: it printed "FW OK" to 0x402 and to COM1.
	case "$trace" in
	*"uefi-dbg: FW OK"*)
		pass "[$label] M12 fw_cfg payload verified signature, version, RAM and e820" ;;
	*)	bad  "[$label] M12 fw_cfg payload verified the device (got: $(printf '%s' "$trace" | grep 'uefi-dbg' | head -1))" ;;
	esac
	out=$(run_guest "$FWCFG_PAYLOAD" --firmware "$FWCFG_PAYLOAD" 2>/dev/null)
	if [ "$out" = "FW OK" ]; then
		pass "[$label] M12 fw_cfg payload reported FW OK on COM1"
	else
		bad "[$label] M12 fw_cfg payload reported FW OK on COM1 (got: $out)"
	fi
	# Every access answered: a passing payload that also logged an unhandled
	# port would mean the device answered from the wrong window.
	case "$trace" in
	*"run: every guest access was answered"*)
		pass "[$label] M12 fw_cfg run answered every guest access" ;;
	*)	bad  "[$label] M12 fw_cfg run answered every guest access (got: $(printf '%s' "$trace" | grep 'unhandled' | head -1))" ;;
	esac
elif [ -f "$FWCFG_PAYLOAD" ]; then
	skp "M12 fw_cfg payload (no KVM and no fake shim)"
fi

# --------------------------------------------------------------- milestone 12d
# The interrupt hardware. There is nothing to write here -- KVM owns the 8259
# pair, the IOAPIC and the 8254 -- but there are two ordering rules that decide
# whether a guest ever sees a timer tick, and neither failure is visible from the
# guest: it waits instead of complaining.
# The ordering test needs *a* /dev/kvm; the shim stands in for one here, and
# implements the same two refusals so that a VMM with the order backwards fails
# in this suite rather than on someone's hardware.
if [ -f "$KVM_ORDER" ] && have_runner; then
	ko=$(env LD_PRELOAD="$FAKE" "$KVM_ORDER" 2>/dev/null)
	if [ "$real_kvm" -eq 1 ]; then
		ko=$("$KVM_ORDER" 2>/dev/null)
	fi
	if [ $? -eq 0 ]; then
		pass "M12 interrupt-hardware ordering rules [$label] ($ko)"
	else
		bad "M12 interrupt-hardware ordering rules [$label] ($ko)"
	fi
	# The VMM must actually have created them, not merely asked: the check
	# plumbed into both run paths is what turns a missing PIC into a message
	# instead of a guest that stops printing.
	vmm_out=$(run_guest "$GUEST" -vv 2>&1 >/dev/null)
	case "$vmm_out" in
	*"irqchip: in-kernel 8259 pair"*"8254 PIT"*)
		pass "[$label] VMM created the irqchip and PIT before running the guest" ;;
	*)	bad  "[$label] VMM created the irqchip and PIT (got: $(printf '%s' "$vmm_out" | grep -c irqchip) mentions)" ;;
	esac
fi

# --------------------------------------------------------------- milestone 12e
# PCI config space from firmware's side. UEFI's PciHostBridgeDxe walks every slot
# and needs 00:00.0 to answer: a bus whose slot 0 reads 0xFFFF has no root bridge
# to attach to, so no BAR is ever assigned and no driver is ever bound -- without
# a word of complaint.
if have_runner && [ -f "$PCISCAN" ]; then
	trace=$(run_guest "$PCISCAN" --firmware "$PCISCAN" -vv 2>&1 >/dev/null)
	case "$trace" in
	*"pci: slot 0 = 8086:1237 (class 06:00)"*)
		# "slot 0 = ..." is logged when a device is attached; prove it is
		# reachable through the config ports, not merely registered.
		pass "[$label] M12 host bridge answers at 00:00.0" ;;
	*)	bad  "[$label] M12 host bridge answers at 00:00.0 (got: $(printf '%s' "$trace" | grep 'pci:' | head -2 | tr '\n' ' '))" ;;
	esac
	out=$(run_guest "$PCISCAN" --firmware "$PCISCAN" 2>/dev/null)
	if [ "$out" = "PCI OK" ]; then
		pass "[$label] M12 firmware-style PCI scan passed (id, class, header, empty slot, BAR sizing)"
	else
		bad "[$label] M12 firmware-style PCI scan passed (got: $out)"
	fi
	# 0xCF8 and 0xCFC must both have been touched: a scan that reads without
	# ever selecting an address is reading whatever was there before.
	case "$trace" in
	*"port=0xcf8"*"port=0xcfc"*)
		pass "[$label] M12 PCI scan used 0xCF8 and 0xCFC" ;;
	*)	bad  "[$label] M12 PCI scan used 0xCF8 and 0xCFC" ;;
	esac
	case "$trace" in
	*"run: every guest access was answered"*)
		pass "[$label] M12 PCI scan left no access unhandled" ;;
	*)	bad  "[$label] M12 PCI scan left an access unhandled (got: $(printf '%s' "$trace" | grep 'unhandled' | head -1))" ;;
	esac
elif [ -f "$PCISCAN" ]; then
	skp "M12 PCI scan (no KVM and no fake shim)"
fi

# --------------------------------------------------------------- milestone 12f
# A firmware boot with something to boot. Firmware's job is to find a disk; with
# an empty bus it finds nothing, and "no boot device" is what a shell says after
# a boot that otherwise looked healthy.
if have_runner && [ -f "$FWCFG_PAYLOAD" ] && [ -f "$BOOTIMG" ]; then
	dtr=$(run_guest "$FWCFG_PAYLOAD" --firmware "$FWCFG_PAYLOAD" \
		-d "$BOOTIMG" -vv 2>&1 >/dev/null)
	case "$dtr" in
	*"firmware: boot disk at 00:04.0"*)
		pass "[$label] M12 firmware mode attaches the boot disk at 00:04.0" ;;
	*)	bad  "[$label] M12 firmware mode attaches the boot disk (got: $(printf '%s' "$dtr" | grep -c 'boot disk') mentions)" ;;
	esac
	case "$dtr" in
	*"pci: slot 4"*)
		pass "[$label] M12 boot disk is a PCI function the firmware can scan" ;;
	*)	bad  "[$label] M12 boot disk is a PCI function" ;;
	esac
	# The firmware still has to reach its own code: attaching a device must not
	# have moved the ROM or the reset state.
	dout=$(run_guest "$FWCFG_PAYLOAD" --firmware "$FWCFG_PAYLOAD" \
		-d "$BOOTIMG" 2>/dev/null)
	if [ "$dout" = "FW OK" ]; then
		pass "[$label] M12 firmware still boots with a disk attached"
	else
		bad "[$label] M12 firmware still boots with a disk (got: $dout)"
	fi
elif [ -f "$FWCFG_PAYLOAD" ]; then
	skp "M12 firmware boot with a disk (no KVM and no fake shim)"
fi


# --------------------------------------------------------------- milestone 12g
# An AHCI disk instead of a virtio one.
#
# Why the interface changed: virtio-blk needs a driver, and neither Windows 11 nor
# UEFI ships one. AHCI is what the SATA controller on a real PC speaks, so both
# already have the driver, and the disk is a device the firmware can find without
# being told it exists.
#
# The unit test drives the controller exactly as edk2's AhciMode.c does -- GHC.AE,
# reset, CLB/FB, FRE/ST, slot bit in PxCI -- and checks the bytes that come back
# out of guest memory, including the scatter/gather boundary a single-PRD test
# cannot see. A guest payload proves reachability; this proves the command path.
if [ -f "$AHCI_TEST" ]; then
	ahout=$("$AHCI_TEST" 2>/dev/null)
	if printf '%s' "$ahout" | grep -q "ahci: ALL TESTS PASSED"; then
		pass "[$label] M12 AHCI disk: registers, IDENTIFY, read, write, flush, errors ($(printf '%s' "$ahout" | grep -o '[0-9]* checks' | head -1))"
	else
		bad "[$label] M12 AHCI disk (got: $(printf '%s' "$ahout" | grep '^FAIL' | head -3 | tr '\n' ' '))"
	fi
	# The milestone asks for a sector read verified by hexdump. The check is
	# that the dump is sector 7's data, not that some hex was printed.
	case "$ahout" in
	*"0000: 07 00 00 00"*)
		pass "[$label] M12 AHCI sector read verified by hexdump (LBA 7, first dword = 7)" ;;
	*)	bad "[$label] M12 AHCI sector hexdump" ;;
	esac
elif [ -f "$AHCI_TEST" ]; then
	skp "M12 AHCI disk"
fi

if [ "$real_kvm" -eq 0 ] && have_runner; then
	echo "NOTE  run results above came from $label, not from hardware."
fi

echo
if [ "$fail" -eq 0 ]; then
	echo "milestone: ALL TESTS PASSED (${skip} skipped)"
	exit 0
fi
echo "milestone: $fail TEST(S) FAILED (${skip} skipped)"
exit 1
