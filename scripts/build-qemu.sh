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
CC="${TOOLCHAIN}/bin/aarch64-linux-android${API_LEVEL}-clang"
CXX="${TOOLCHAIN}/bin/aarch64-linux-android${API_LEVEL}-clang++"

if [ ! -x "${CC}" ]; then
  echo "ERROR: NDK clang not found at ${CC}" >&2
  exit 1
fi

# 3) Configure ------------------------------------------------------------
# This is the target configuration. Android cross-compilation additionally
# needs a Meson cross-file for Bionic and compatibility patches for host APIs
# that Bionic lacks — reviewed and validated in Milestone 1.
mkdir -p build-android && cd build-android

../configure \
  --cross-prefix=aarch64-linux-android- \
  --cc="${CC}" \
  --cxx="${CXX}" \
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
