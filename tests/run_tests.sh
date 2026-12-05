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

# ---------------------------------------------------------------- milestone 1
# Prefer a real KVM run. If there is no /dev/kvm, fall back to the fakekvm shim
# and report those results as FAKE so they are never mistaken for hardware runs.
real_kvm=0
if [ -r /dev/kvm ] && [ -w /dev/kvm ]; then
	real_kvm=1
	RUN="$BIN"
else
	if [ -z "$FAKE" ] || [ ! -f "$FAKE" ]; then
		skp "guest runs (no /dev/kvm and no fakekvm.so)"
		skp "stdout is exactly 'Hello'"
		echo
		echo "milestone: ALL TESTS PASSED (${skip} skipped)"
		exit 0
	fi
	RUN="env LD_PRELOAD=$FAKE $BIN"
fi

if [ "$real_kvm" -eq 1 ]; then
	label="real KVM"
	out=$("$BIN" -g "$GUEST" 2>/dev/null); rc=$?
else
	label="FAKE KVM shim"
	out=$(env LD_PRELOAD="$FAKE" "$BIN" -g "$GUEST" 2>/dev/null); rc=$?
fi

if [ "$rc" -eq 0 ]; then pass "[$label] guest ran and HLTed cleanly (exit 0)"
else bad "[$label] guest ran and HLTed cleanly (exit $rc)"; fi

if [ "$out" = "Hello" ]; then
	pass "[$label] stdout is exactly 'Hello'"
else
	bad "[$label] stdout is exactly 'Hello' (got: $(printf '%s' "$out" | od -An -c | tr -s ' '))"
fi

trace=$( { if [ "$real_kvm" -eq 1 ]; then "$BIN" -vv -g "$GUEST"; else env LD_PRELOAD="$FAKE" "$BIN" -vv -g "$GUEST"; fi; } 2>&1 >/dev/null )

case "$trace" in
*"real mode CS:IP=0000:7c00"*) pass "[$label] vCPU entered real mode at 0000:7C00" ;;
*)                             bad  "[$label] vCPU entered real mode at 0000:7C00" ;;
esac

case "$trace" in
*"IO out port=0x3f8"*) pass "[$label] KVM_EXIT_IO handled for port 0x3f8" ;;
*)                     bad  "[$label] KVM_EXIT_IO handled for port 0x3f8" ;;
esac

case "$trace" in
*"HLT"*) pass "[$label] KVM_EXIT_HLT ends the run loop" ;;
*)       bad  "[$label] KVM_EXIT_HLT ends the run loop" ;;
esac

# Guest memory must be 64 KiB and registered at guest phys 0 (slot 0).
case "$trace" in
*"64 KiB registered at guest phys 0x0 (slot 0)"*) pass "[$label] 64 KiB RAM registered at GPA 0, slot 0" ;;
*)                                                bad  "[$label] 64 KiB RAM registered at GPA 0, slot 0" ;;
esac

if [ "$real_kvm" -eq 0 ]; then
	echo "NOTE  milestone-1 results above came from $label, not from hardware."
fi

echo
if [ "$fail" -eq 0 ]; then
	echo "milestone: ALL TESTS PASSED (${skip} skipped)"
	exit 0
fi
echo "milestone: $fail TEST(S) FAILED (${skip} skipped)"
exit 1
