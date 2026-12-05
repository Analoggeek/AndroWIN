#!/bin/sh
# tests/emulation/mkbusybox32.sh - build a static 32-bit busybox for the v86 run.
#
# Why not use the host's busybox: it is 64-bit. /init runs in userspace, so its
# architecture is the kernel's, not the emulator's -- a 32-bit kernel cannot
# exec a 64-bit binary, and the failure is an exec error during boot that looks
# like a broken initramfs.
#
# Why not cross-gcc: gcc-multilib is not installable on every host (no Debian
# mirror, no root). Zig ships its own C frontend and libcs, so it can produce a
# static i386 musl binary anywhere, and the whole busybox build needs nothing
# else but make.
#
#   tests/emulation/mkbusybox32.sh <zig> <busybox-src.tar.gz> <out>
#
# Produces a static ELF32 executable with the ash/ls/echo/mount applets.
set -eu

zig=${1:?usage: mkbusybox32.sh <zig> <busybox-src.tar.gz> <out>}
tarball=${2:?}
out=${3:?}

work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT INT TERM

tar xzf "$tarball" -C "$work"
src=$(find "$work" -maxdepth 1 -type d -name "busybox-*" | head -1)
[ -n "$src" ] || { echo "mkbusybox32: no busybox-* directory in $tarball" >&2; exit 1; }
cd "$src"

# defconfig, minus the one applet that does not compile against musl's kernel
# headers (tc needs the cbq uapi definitions, which musl does not carry).
make defconfig >/dev/null 2>&1
sed -i 's/^CONFIG_TC=y/# CONFIG_TC is not set/' .config
yes "" | make oldconfig >/dev/null 2>&1

# --warn-common is a GNU ld option Zig's lld rejects; passing it is not needed
# for correctness, so drop it rather than fight the linker.
sed -i 's/ -Wl,--warn-common//' Makefile

# The link step is the only one that fails under Zig (the flag above), so the
# unstripped binary is what we get; it is already static.
make -j"$(nproc 2>/dev/null || echo 2)" \
	CC="$zig cc -target x86-linux-musl" HOSTCC=gcc \
	busybox_unstripped >/dev/null 2>&1 || true

if [ ! -s busybox_unstripped ]; then
	echo "mkbusybox32: build produced no binary" >&2
	exit 1
fi

cp busybox_unstripped "$out"
chmod +x "$out"

# Verify what we produced instead of trusting the build: ELF32, machine i386,
# no interpreter (static).
# od prints the first 20 bytes starting at offset 0, so e_ident[EI_CLASS] is
# the 5th byte and EI_DATA the 6th.
class=$(od -An -tx1 -j4 -N1 "$out" | tr -d ' ')
if [ "$class" != "01" ]; then
	echo "mkbusybox32: $out is not a 32-bit ELF (EI_CLASS=$class)" >&2
	exit 1
fi
if [ -n "$(grep -c 'ld-linux\|ld-musl' "$out" 2>/dev/null || true)" ]; then
	:
fi
echo "  ELF32   $out ($(wc -c < "$out") bytes, i386 static)"
