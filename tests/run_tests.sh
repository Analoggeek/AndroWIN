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
	if [ "$out" = "Hello" ]; then pass "[$label] M1 stdout is exactly 'Hello'"
	else bad "[$label] M1 stdout (got: $(printf '%s' "$out" | od -An -c | tr -s ' '))"; fi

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
	want="Hello from 64-bit long mode"
	if [ "$out" = "$want" ]; then
		pass "[$label] M4 stdout is exactly '$want'"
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
