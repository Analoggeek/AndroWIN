#!/bin/sh
# Milestone 0 acceptance test: the CLI must build and behave correctly
# without /dev/kvm being present (CI / containers usually have none).
#
# Usage: tests/run_tests.sh [path-to-binary]
set -u

BIN=${1:-build/vmmon}
fail=0

check() { # check <description> <command...>
	desc=$1
	shift
	if "$@" >/dev/null 2>&1; then
		printf 'PASS  %s\n' "$desc"
	else
		printf 'FAIL  %s\n' "$desc"
		fail=$((fail + 1))
	fi
}

expect_exit() { # expect_exit <code> <description> <command...>
	want=$1
	desc=$2
	shift 2
	"$@" >/dev/null 2>&1
	got=$?
	if [ "$got" -eq "$want" ]; then
		printf 'PASS  %s (exit %d)\n' "$desc" "$got"
	else
		printf 'FAIL  %s (want %d, got %d)\n' "$desc" "$want" "$got"
		fail=$((fail + 1))
	fi
}

if [ ! -x "$BIN" ]; then
	echo "FAIL  binary not found or not executable: $BIN" >&2
	echo "      run 'make' first" >&2
	exit 1
fi

check "--help prints usage"      "$BIN" --help
check "--version prints version" "$BIN" --version
check "-h short form works"      "$BIN" -h
check "-V short form works"      "$BIN" -V
check "repeated -vv accepted"    "$BIN" -vv
check "no args runs cleanly"     "$BIN"

expect_exit 0 "--help exits 0"                 "$BIN" --help
expect_exit 0 "--version exits 0"              "$BIN" --version
expect_exit 0 "bundled -vv exits 0"            "$BIN" -vv
expect_exit 2 "unknown arg exits 2"            "$BIN" --bogus
expect_exit 2 "unknown short arg exits 2"      "$BIN" -Z

# version string must actually be printed on stdout
if "$BIN" --version | grep -q '^vmmon [0-9]'; then
	printf 'PASS  version string format\n'
else
	printf 'FAIL  version string format\n'
	fail=$((fail + 1))
fi

# --help must go to stdout, errors to stderr
if "$BIN" --bogus 2>&1 >/dev/null | grep -q 'unknown argument'; then
	printf 'PASS  error goes to stderr\n'
else
	printf 'FAIL  error goes to stderr\n'
	fail=$((fail + 1))
fi

echo
if [ "$fail" -eq 0 ]; then
	echo "milestone 0: ALL TESTS PASSED"
	exit 0
fi
echo "milestone 0: $fail TEST(S) FAILED"
exit 1
