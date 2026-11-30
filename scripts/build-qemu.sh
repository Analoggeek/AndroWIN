#!/usr/bin/env bash
# AndroWIN — cross-compile QEMU for Android (arm64-v8a host).
#
# Produces one host package containing all guest system-emulation targets:
#   aarch64-softmmu  (Windows ARM64 — primary target)
#   x86_64-softmmu   (Windows x64 — TCG emulation)
#   i386-softmmu     (Windows x86 — TCG emulation)
#
# IMPORTANT: a desktop ./configure && ninja does NOT produce Android binaries.
# Android uses Bionic — this script encodes the intended cross-compilation flow
# with the NDK toolchain and must be validated on physical hardware before
# release (docs/BUILD.md §3). It aborts loudly rather than pretending success.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
QEMU_SRC="${ROOT}/native-engine/qemu"
OUT="${ROOT}/native-engine/out/arm64-v8a"
QEMU_TAG="${QEMU_TAG:-v10.2.0}"   # pinned for reproducible builds

: "${ANDROID_NDK_HOME:?Set ANDROID_NDK_HOME to your pinned NDK (docs/BUILD.md)}"
API_LEVEL="${API_LEVEL:-29}"

echo "==> AndroWIN QEMU engine build"
echo "    source : ${QEMU_SRC} (${QEMU_TAG})"
echo "    output : ${OUT}"
echo "    NDK    : ${ANDROID_NDK_HOME}"

# 1) Source ---------------------------------------------------------------
if [ ! -d "${QEMU_SRC}/.git" ]; then
  echo "==> Cloning QEMU ${QEMU_TAG}"
  mkdir -p "${QEMU_SRC}"
  git clone https://gitlab.com/qemu-project/qemu.git "${QEMU_SRC}"
fi
cd "${QEMU_SRC}"
git fetch --tags
git checkout "${QEMU_TAG}"
git submodule update --init --recursive

# 2) Toolchain ------------------------------------------------------------
TOOLCHAIN="${ANDROID_NDK_HOME}/toolchains/llvm/prebuilt/linux-x86_64"
API_TAG="aarch64-linux-android${API_LEVEL}"
CC="${TOOLCHAIN}/bin/${API_TAG}-clang"
CXX="${TOOLCHAIN}/bin/${API_TAG}-clang++"

if [ ! -x "${CC}" ]; then
  echo "ERROR: NDK clang not found at ${CC}" >&2
  exit 1
fi

# 3) Configure ------------------------------------------------------------
# Flags validated against the pinned QEMU source (configure +
# scripts/meson-buildoptions.sh) — do NOT invent flags: QEMU's configure
# rejects unknown options with "ERROR: unknown option".
#
# QEMU generates its own meson cross file (config-meson.cross) from
# --cross-prefix/--cc/--cxx and embeds EXTRA_CFLAGS/EXTRA_LDFLAGS in it,
# including the [host_machine] section. The Android/Bionic settings
# (sysroot, API level, PIC) are delivered through --extra-cflags/--extra-ldflags.
# The repo's Android compatibility patches (for host APIs Bionic lacks) apply
# on top of the pinned QEMU tag and are validated in Milestone 1 (docs/BUILD.md).
SYSROOT="${TOOLCHAIN}/sysroot"
ANDROID_CFLAGS="--sysroot=${SYSROOT} -fPIC -D__ANDROID_API__=${API_LEVEL}"
ANDROID_LDFLAGS="--sysroot=${SYSROOT} -fPIC"

cd "${QEMU_SRC}"
rm -rf build-android && mkdir -p build-android && cd build-android

../configure \
  --cross-prefix="${API_TAG}-" \
  --cc="${CC}" \
  --cxx="${CXX}" \
  --extra-cflags="${ANDROID_CFLAGS}" \
  --extra-ldflags="${ANDROID_LDFLAGS}" \
  --target-list=aarch64-softmmu,x86_64-softmmu,i386-softmmu \
  --enable-tcg \
  --disable-kvm \
  --disable-werror \
  --disable-docs \
  --disable-gtk \
  --disable-sdl \
  --disable-guest-agent \
  --disable-tools \
  --prefix=/opt/androwin

# 4) Build ----------------------------------------------------------------
ninja -v

# 5) Stage ----------------------------------------------------------------
mkdir -p "${OUT}"
for bin in qemu-system-aarch64 qemu-system-x86_64 qemu-system-i386; do
  [ -f "${bin}" ] && cp -v "${bin}" "${OUT}/"
done
echo "==> Staged engine binaries in ${OUT}"
echo "    TODO(M1): strip + package as libandrowin-engine.so / companion binary,"
echo "    then link into android-app via CMakeLists.txt."
