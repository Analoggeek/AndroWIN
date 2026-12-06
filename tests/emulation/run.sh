#!/bin/sh
# tests/emulation/run.sh - boot the kernel and initramfs under v86.
#
# Why this exists, and why it is not in run_tests.sh:
#
# vmmon can only execute a kernel through /dev/kvm. On a host without it -- a
# container, a cloud runner, a machine whose hypervisor hides vmx/svm -- the
# serial log has never been observed, only predicted. The unit tests cover the
# *loader's* half of the contract (boot_params, E820, placement) and the
# handoff is checked against a real bzImage up to KVM_RUN, but "does a shell
# prompt appear" needs a kernel actually executing.
#
# v86 is an independent x86 emulator (a different device model, a different
# implementation, no KVM). It runs the same bytes: the bzImage, the initramfs,
# and the /init inside it. What it validates is therefore the *image* -- kernel
# config, cpio format, busybox linkage, /init's console handling -- not vmmon's
# boot protocol implementation. Two different things, both needed, and this
# one is the half that a KVM-less host can still prove.
#
# v86 does not support 64-bit kernels, so the kernel booted here must be a
# 32-bit build. vmmon itself only enters 64-bit kernels (that is the protocol
# it implements); the 32-bit image exists purely so this check can run.
#
#   tests/emulation/run.sh --kernel bz32 --initrd ir32.cpio.gz \
#       --v86 /path/to/v86 --bios /path/to/seabios.bin [--vga-bios ...]
#
# Exit 0 when the shell echoes the marker back, 1 otherwise.
set -eu

here=$(dirname "$0")
kernel=; initrd=; v86=; bios=; vgabios=; seconds=150

while [ $# -gt 0 ]; do
	case $1 in
	--kernel)    kernel=$2; shift 2 ;;
	--initrd)    initrd=$2; shift 2 ;;
	--v86)       v86=$2; shift 2 ;;
	--bios)      bios=$2; shift 2 ;;
	--vga-bios)  vgabios=$2; shift 2 ;;
	--seconds)   seconds=$2; shift 2 ;;
	*) echo "run.sh: unknown argument $1" >&2; exit 2 ;;
	esac
done

for v in kernel initrd v86 bios; do
	eval "val=\$$v"
	if [ -z "$val" ]; then
		echo "run.sh: --$v is required" >&2
		exit 2
	fi
done

if ! command -v node >/dev/null 2>&1; then
	echo "run.sh: node is required (v86 is a JavaScript/WASM emulator)" >&2
	exit 3
fi

set -- node "$here/boot-with-v86.mjs" \
	--kernel "$kernel" --initrd "$initrd" \
	--v86 "$v86" --bios "$bios" --seconds "$seconds"
if [ -n "$vgabios" ]; then
	set -- "$@" --vga-bios "$vgabios"
fi

exec "$@"
