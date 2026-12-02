#!/usr/bin/env bash
# AndroWIN — build the complete engine package for Android (aarch64 devices):
#   1) Cross-build engine dependencies (zlib, libffi, pcre2, glib, pixman,
#      libslirp) FOR ANDROID — all static, so the QEMU binaries are
#      self-contained (only Bionic system libs at runtime).
#   2) Cross-build QEMU v10.2.0 (aarch64/x86_64/i386 softmmu targets, TCG).
#   3) Build UEFI guest firmware (scripts/build-firmware.sh — host compiler).
#   4) Stage + package as engine.tar.gz and emit engine-manifest.json with
#      real SHA-256 hashes (the manifest format the app's ManifestVerifier
#      parses: engine_version + components[{name, sha256, required}]).
#
# Requirements:
#   - ANDROID_NDK_HOME: Android NDK r26+ root
#   - Host tools: git, curl, cmake, ninja, meson, pkg-config, python3, tar
#   - For firmware: nasm, acpica-tools (iasl), uuid-dev
#
# Outputs (native-engine/out/):
#   engine.tar.gz          — components/qemu-system-* + firmware/*.fd
#   engine-manifest.json   — SHA-256 manifest (release asset "engine-manifest.json")
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
OUT="${ROOT}/native-engine/out"
DEPS="${OUT}/deps"
SRC="${OUT}/src"
STAGE="${OUT}/engine"
JOBS="$(nproc)"

: "${ANDROID_NDK_HOME:?Set ANDROID_NDK_HOME to the Android NDK root (r26+)}"
TOOLCHAIN="${ANDROID_NDK_HOME}/toolchains/llvm/prebuilt/linux-x86_64"
API=29
TRIPLE="aarch64-linux-android${API}"
export CC="${TOOLCHAIN}/bin/${TRIPLE}-clang"
export CXX="${TOOLCHAIN}/bin/${TRIPLE}-clang++"
export AR="${TOOLCHAIN}/bin/llvm-ar"
export RANLIB="${TOOLCHAIN}/bin/llvm-ranlib"
export STRIP="${TOOLCHAIN}/bin/llvm-strip"
READELF="${TOOLCHAIN}/bin/llvm-readelf"
for tool in "${CC}" "${CXX}" "${AR}" "${READELF}"; do
  [ -x "${tool}" ] || { echo "NDK toolchain missing: ${tool}" >&2; exit 1; }
done

fetch() {
  # fetch <url> <dest-tarball> <strip-components> <dest-dir>
  local url="$1" tarball="$2" strip="$3" dest="$4"
  mkdir -p "${dest}"
  if [ ! -f "${tarball}" ]; then
    echo "==> fetching ${url}"
    curl -fsSL --retry 3 "${url}" -o "${tarball}"
  fi
  rm -rf "${dest:?}"/*
  tar -xf "${tarball}" -C "${dest}" --strip-components="${strip}"
}

# ---------------------------------------------------------------- deps ----
mkdir -p "${OUT}" "${DEPS}" "${SRC}"

# Static-only dependency chain: pkg-config must report private libs too so
# QEMU's final link resolves glib's pcre2/ffi needs. A wrapper adds --static.
PKGCONF_STATIC="${SRC}/pkg-config-static"
cat > "${PKGCONF_STATIC}" <<'PCEOF'
#!/bin/sh
exec pkg-config --static "$@"
PCEOF
chmod +x "${PKGCONF_STATIC}"
export PKG_CONFIG_LIBDIR="${DEPS}/lib/pkgconfig"
export PKG_CONFIG_PATH="${DEPS}/lib/pkgconfig"

CROSS_FILE="${SRC}/android-cross.ini"
cat > "${CROSS_FILE}" <<XEOF
[binaries]
c = '${CC}'
cpp = '${CXX}'
ar = '${AR}'
ranlib = '${RANLIB}'
strip = '${STRIP}'
pkgconfig = '${PKGCONF_STATIC}'

[host_machine]
system = 'android'
cpu_family = 'aarch64'
cpu = 'aarch64'
endian = 'little'
XEOF

build_zlib() {
  [ -f "${DEPS}/.stamp-zlib" ] && { echo "==> zlib (cached)"; return; }
  echo "==> zlib"
  fetch "https://codeload.github.com/madler/zlib/tar.gz/refs/tags/v1.3.1" \
    "${SRC}/zlib.tar.gz" 1 "${SRC}/zlib"
  cmake -S "${SRC}/zlib" -B "${SRC}/zlib-build" -G Ninja \
    -DCMAKE_TOOLCHAIN_FILE="${ANDROID_NDK_HOME}/build/cmake/android.toolchain.cmake" \
    -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM="android-${API}" \
    -DCMAKE_INSTALL_PREFIX="${DEPS}" -DCMAKE_BUILD_TYPE=Release \
    -DBUILD_SHARED_LIBS=OFF
  cmake --build "${SRC}/zlib-build" -j "${JOBS}"
  cmake --install "${SRC}/zlib-build"
  touch "${DEPS}/.stamp-zlib"
}

build_libffi() {
  [ -f "${DEPS}/.stamp-libffi" ] && { echo "==> libffi (cached)"; return; }
  echo "==> libffi"
  # The release asset ships autotools-generated configure (the git tag
  # tarball does not, and libtool 2.5 broke regenerating it). Direct asset
  # URLs get rate-limited (HTTP 618) on shared runners, so prefer the
  # authenticated gh api download when a token is available.
  local tarball="${SRC}/libffi.tar.gz"
  if [ ! -f "${tarball}" ]; then
    if command -v gh >/dev/null 2>&1 && [ -n "${GITHUB_TOKEN:-${GH_TOKEN:-}}" ]; then
      echo "==> fetching libffi 3.4.6 (gh api release asset)"
      local asset_id
      asset_id="$(gh api "repos/libffi/libffi/releases/tags/v3.4.6" \
        --jq '.assets[] | select(.name == "libffi-3.4.6.tar.gz") | .id')"
      gh api "repos/libffi/libffi/releases/assets/${asset_id}" \
        -H "Accept: application/octet-stream" > "${tarball}"
    else
      echo "==> fetching libffi 3.4.6 (release asset URL)"
      curl -fsSL --retry 6 --retry-all-errors --retry-delay 15 \
        "https://github.com/libffi/libffi/releases/download/v3.4.6/libffi-3.4.6.tar.gz" \
        -o "${tarball}"
    fi
  fi
  mkdir -p "${SRC}/libffi"
  rm -rf "${SRC}/libffi"/*
  tar -xf "${tarball}" -C "${SRC}/libffi" --strip-components=1
  cd "${SRC}/libffi"
  ./configure --host=aarch64-linux-android --prefix="${DEPS}" \
    --disable-docs --disable-multi-os-directory --disable-shared --enable-static
  make -j "${JOBS}"
  make install
  cd "${ROOT}"
  touch "${DEPS}/.stamp-libffi"
}

build_pcre2() {
  [ -f "${DEPS}/.stamp-pcre2" ] && { echo "==> pcre2 (cached)"; return; }
  echo "==> pcre2"
  fetch "https://codeload.github.com/PCRE2Project/pcre2/tar.gz/refs/tags/pcre2-10.43" \
    "${SRC}/pcre2.tar.gz" 1 "${SRC}/pcre2"
  cmake -S "${SRC}/pcre2" -B "${SRC}/pcre2-build" -G Ninja \
    -DCMAKE_TOOLCHAIN_FILE="${ANDROID_NDK_HOME}/build/cmake/android.toolchain.cmake" \
    -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM="android-${API}" \
    -DCMAKE_INSTALL_PREFIX="${DEPS}" -DCMAKE_BUILD_TYPE=Release \
    -DBUILD_SHARED_LIBS=OFF -DPCRE2_BUILD_TESTS=OFF -DPCRE2_BUILD_PCRE2GREP=OFF
  cmake --build "${SRC}/pcre2-build" -j "${JOBS}"
  cmake --install "${SRC}/pcre2-build"
  touch "${DEPS}/.stamp-pcre2"
}

build_glib() {
  [ -f "${DEPS}/.stamp-glib" ] && { echo "==> glib (cached)"; return; }
  echo "==> glib"
  fetch "https://codeload.github.com/GNOME/glib/tar.gz/refs/tags/2.78.6" \
    "${SRC}/glib.tar.gz" 1 "${SRC}/glib"
  # glib's gvdb is a git submodule — codeload tarballs ship it as an empty
  # dir and meson then refuses ("Subproject exists but has no meson.build").
  # Populate it from the exact commit gvdb.wrap pins.
  fetch "https://codeload.github.com/GNOME/gvdb/tar.gz/0854af0fdb6d527a8d1999835ac2c5059976c210" \
    "${SRC}/gvdb.tar.gz" 1 "${SRC}/gvdb"
  rm -rf "${SRC}/glib/subprojects/gvdb"
  cp -r "${SRC}/gvdb" "${SRC}/glib/subprojects/gvdb"
  meson setup "${SRC}/glib-build" "${SRC}/glib" \
    --cross-file "${CROSS_FILE}" --prefix "${DEPS}" \
    --libdir lib -Dbuildtype=release \
    -Dtests=false -Dgtk_doc=false -Dinstalled_tests=false \
    -Dselinux=disabled -Dlibmount=disabled -Dman=false \
    -Ddtrace=false -Dsystemtap=false -Dsysprof=disabled -Dlibelf=disabled \
    -Dnls=disabled -Ddefault_library=static
  ninja -C "${SRC}/glib-build" -j "${JOBS}"
  ninja -C "${SRC}/glib-build" install
  touch "${DEPS}/.stamp-glib"
}

build_pixman() {
  [ -f "${DEPS}/.stamp-pixman" ] && { echo "==> pixman (cached)"; return; }
  echo "==> pixman"
  # gitlab.freedesktop.org archives are bot-filtered; use a tagged GitHub
  # mirror of the official repo instead (identical tree, has meson.build).
  fetch "https://codeload.github.com/sailfishos-mirror/pixman/tar.gz/refs/tags/pixman-0.43.4" \
    "${SRC}/pixman.tar.gz" 1 "${SRC}/pixman"
  meson setup "${SRC}/pixman-build" "${SRC}/pixman" \
    --cross-file "${CROSS_FILE}" --prefix "${DEPS}" \
    --libdir lib -Dbuildtype=release -Ddefault_library=static
  ninja -C "${SRC}/pixman-build" -j "${JOBS}"
  ninja -C "${SRC}/pixman-build" install
  touch "${DEPS}/.stamp-pixman"
}

build_libslirp() {
  [ -f "${DEPS}/.stamp-libslirp-v3" ] && { echo "==> libslirp (cached)"; return; }
  echo "==> libslirp"
  fetch "https://codeload.github.com/qemu/libslirp/tar.gz/refs/tags/v4.9.0" \
    "${SRC}/libslirp.tar.gz" 1 "${SRC}/libslirp"
  # static=true: the shared-lib path leaks its version script into test
  # executables (ncsitest) which lld rejects; static avoids the whole issue.
  meson setup "${SRC}/libslirp-build" "${SRC}/libslirp" \
    --cross-file "${CROSS_FILE}" --prefix "${DEPS}" \
    --libdir lib -Dbuildtype=release \
    -Dstatic=true
  ninja -C "${SRC}/libslirp-build" -j "${JOBS}"
  ninja -C "${SRC}/libslirp-build" install
  # libslirp's static build installs only headers + slirp.pc, and its archive
  # is a THIN archive referencing libslirp.a.p/*.o. Repack those objects into
  # a real archive in deps/lib so QEMU's link resolves them after staging.
  "${AR}" rcs "${DEPS}/lib/libslirp.a" "${SRC}/libslirp-build/libslirp.a.p/"*.o
  touch "${DEPS}/.stamp-libslirp-v3"
}

# ---------------------------------------------------------------- qemu ----
build_qemu() {
  echo "==> QEMU v10.2.0"
  fetch "https://codeload.github.com/qemu/qemu/tar.gz/refs/tags/v10.2.0" \
    "${SRC}/qemu.tar.gz" 1 "${SRC}/qemu"
  QEMU_SRC="${SRC}/qemu"
  SYSROOT="${TOOLCHAIN}/sysroot"
  # QEMU's meson probes has_function('fallocate') without a prefix (false
  # negative on Bionic) while the FALLOC_* flag probes succeed, which leaves
  # do_fallocate undefined but its callers compiled (block/file-posix.c).
  # (1) give the probe its header; (2) tie the flag-only blocks to
  # CONFIG_FALLOCATE so the inconsistent combination cannot compile.
  sed -i "s/has_function('fallocate')/has_function('fallocate', prefix: '#include <fcntl.h>')/" \
    "${QEMU_SRC}/meson.build"
  sed -i \
    -e 's/^#ifdef CONFIG_FALLOCATE_ZERO_RANGE$/#if defined(CONFIG_FALLOCATE_ZERO_RANGE) \&\& defined(CONFIG_FALLOCATE)/' \
    -e 's/^#ifdef CONFIG_FALLOCATE_PUNCH_HOLE$/#if defined(CONFIG_FALLOCATE_PUNCH_HOLE) \&\& defined(CONFIG_FALLOCATE)/' \
    "${QEMU_SRC}/block/file-posix.c"
  # The NDK stubs do not export POSIX shm_open/shm_unlink at any API level
  # (the meson probe was right), but util/oslib-posix.c uses them in
  # qemu_shm_alloc. Route that function through ASharedMemory_create (public
  # NDK API 26+, libandroid) and compile the POSIX calls out on Android.
  python3 - "${QEMU_SRC}/util/oslib-posix.c" <<'PYEOF'
import sys
path = sys.argv[1]
src = open(path).read()
old_a = "    fd = shm_open(shm_name->str, oflag, mode);"
new_a = """#ifdef __ANDROID__
    fd = ASharedMemory_create(shm_name->str, size);
    if (fd >= 0) {
        return fd;
    }
    error_setg_errno(errp, errno, "failed to create Android shared memory");
    return -1;
#else
    fd = shm_open(shm_name->str, oflag, mode);
#endif"""
old_b = "    shm_unlink(shm_name->str);"
new_b = """#ifndef __ANDROID__
    shm_unlink(shm_name->str);
#endif"""
assert old_a in src and old_b in src
src = src.replace(old_a, new_a).replace(old_b, new_b)
open(path, "w").write(src)
print("patched", path)
PYEOF
  # Bionic ships no prototypes for POSIX shm_open/shm_unlink anywhere in its
  # headers (the symbols exist in libc since API 26). qemu/oslib-posix.c uses
  # them unconditionally. Force-include a compat header that declares them.
  cat > "${SRC}/android-compat.h" <<'ACHEOF'
#pragma once
#if defined(__ANDROID__)
#include <sys/types.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <android/sharedmem.h>
int shm_open(const char* name, int flag, mode_t mode);
int shm_unlink(const char* name);
/* Bionic's <sys/stat.h> defines st_*time_nsec as macros (st_*tim.tv_nsec)
 * for old BSD code; they collide with QEMU struct fields of the same name.
 * Only the _nsec macros are removed — code legitimately uses st_mtime etc. */
#undef st_atime_nsec
#undef st_mtime_nsec
#undef st_ctime_nsec
#endif
ACHEOF
  ANDROID_CFLAGS="--sysroot=${SYSROOT} -fPIC -I${DEPS}/include -include ${SRC}/android-compat.h"
  ANDROID_LDFLAGS="--sysroot=${SYSROOT} -fPIC -L${DEPS}/lib -llog -landroid"
  # QEMU's configure writes its own cross file; it takes pkg-config from the
  # PKG_CONFIG env (falling back to <cross-prefix>pkg-config otherwise).
  export PKG_CONFIG="${PKGCONF_STATIC}"
  # Same pattern for binutils-style tools: the NDK ships llvm-nm/llvm-objcopy,
  # not <cross-prefix>nm. (configure: nm="${NM-${cross_prefix}nm}", etc.)
  export NM="${TOOLCHAIN}/bin/llvm-nm"
  export OBJCOPY="${TOOLCHAIN}/bin/llvm-objcopy"
  # That generated cross file declares system='linux', so QEMU's meson
  # requires librt — Bionic folds it into libc and the NDK ships none.
  # An empty stub archive satisfies find_library('rt').
  [ -f "${DEPS}/lib/librt.a" ] || "${AR}" rcs "${DEPS}/lib/librt.a"

  mkdir -p "${QEMU_SRC}/build-android"
  cd "${QEMU_SRC}/build-android"
  ../configure \
    --cross-prefix="${TRIPLE}-" \
    --cc="${CC}" \
    --cxx="${CXX}" \
    --extra-cflags="${ANDROID_CFLAGS}" \
    --extra-ldflags="${ANDROID_LDFLAGS}" \
    --target-list=aarch64-softmmu,x86_64-softmmu,i386-softmmu \
    --enable-tcg \
    --disable-kvm \
    --disable-capstone \
    --disable-vhost-kernel \
    --disable-vhost-net \
    --disable-vhost-vdpa \
    --disable-vhost-user \
    --disable-vhost-crypto \
    --disable-vhost-user-blk-server \
    --disable-libvduse \
    --disable-vduse-blk-export \
    --disable-virtfs \
    --disable-werror \
    --disable-docs \
    --disable-gtk \
    --disable-sdl \
    --disable-guest-agent \
    --disable-tools \
    --prefix=/opt/androwin
  ninja qemu-system-aarch64 qemu-system-x86_64 qemu-system-i386 -j "${JOBS}"
  cd "${ROOT}"
}

# ------------------------------------------------------------- firmware ---
build_firmware() {
  echo "==> UEFI firmware (EDK II)"
  # edk2's X64 ExceptionHandlerAsm trips nasm 2.16 ("instruction not valid
  # with 32-bit operand size"); build the known-good nasm 2.15.05 and use it.
  local nasm_prefix="${SRC}/nasm-2.15.05-install"
  if [ ! -x "${nasm_prefix}/bin/nasm" ]; then
    fetch "https://www.nasm.us/pub/nasm/releasebuilds/2.15.05/nasm-2.15.05.tar.xz" \
      "${SRC}/nasm.tar.xz" 1 "${SRC}/nasm"
    # Host tool — build with the host compiler, not the NDK cross env.
    (
      cd "${SRC}/nasm"
      env -u CC -u CXX -u AR -u RANLIB -u STRIP -u NM -u OBJCOPY \
        ./configure --prefix="${nasm_prefix}"
      env -u CC -u CXX -u AR -u RANLIB -u STRIP -u NM -u OBJCOPY \
        make -j "${JOBS}" install
    )
  fi
  # Host tools (BaseTools) must build with the HOST compiler — the NDK cross
  # env exported above would leak in via $CC. ArmVirtQemu (AARCH64 guest)
  # additionally needs an aarch64 cross gcc (GCC5_AARCH64_PREFIX).
  env -u CC -u CXX -u AR -u RANLIB -u STRIP -u NM -u OBJCOPY \
    -u PKG_CONFIG -u PKG_CONFIG_LIBDIR -u PKG_CONFIG_PATH \
    PATH="${nasm_prefix}/bin:${PATH}" \
    GCC5_AARCH64_PREFIX=aarch64-linux-gnu- \
    "${ROOT}/scripts/build-firmware.sh"
}

# --------------------------------------------------------------- stage ----
stage_and_package() {
  mkdir -p "${STAGE}/components" "${STAGE}/firmware"
  for bin in qemu-system-aarch64 qemu-system-x86_64 qemu-system-i386; do
    src="${SRC}/qemu/build-android/${bin}"
    [ -f "${src}" ] || { echo "missing ${src}" >&2; exit 1; }
    # Self-containment assertion: static deps must not leak back as .so needs.
    if "${READELF}" -d "${src}" | grep -E "NEEDED" | grep -E "glib|pixman|slirp|pcre|ffi"; then
      echo "ERROR: ${bin} dynamically links engine deps — they must be static" >&2
      exit 1
    fi
    "${STRIP}" --strip-unneeded "${src}"
    cp -v "${src}" "${STAGE}/components/"
  done
  for fw in QEMU_EFI.fd OVMF.fd OVMF32.fd; do
    src="${OUT}/firmware/${fw}"
    [ -f "${src}" ] || { echo "missing ${src}" >&2; exit 1; }
    cp -v "${src}" "${STAGE}/firmware/"
  done

  # QEMU option ROMs — without kvmvapic.bin / efi-*.rom / vgabios-*.bin the
  # engine aborts at init ("failed to find romfile") before its QMP control
  # socket ever comes up. Ship the ROM set the bundled machine/NIC defaults
  # reach for, next to the binaries (components/pc-bios — the launcher passes
  # -L <components>/pc-bios).
  mkdir -p "${STAGE}/components/pc-bios"
  roms=("${SRC}/qemu/pc-bios/kvmvapic.bin" "${SRC}/qemu/pc-bios/vapic.bin"
        "${SRC}/qemu/pc-bios/seq64.bin" "${SRC}/qemu/pc-bios/bios.bin"
        "${SRC}/qemu/pc-bios/bios-256k.bin")
  shopt -s nullglob
  roms+=("${SRC}"/qemu/pc-bios/multiboot*.bin "${SRC}"/qemu/pc-bios/linuxboot*.bin
         "${SRC}"/qemu/pc-bios/vgabios*.bin "${SRC}"/qemu/pc-bios/efi-*.rom
         "${SRC}"/qemu/pc-bios/pxe-*.rom)
  shopt -u nullglob
  for rom in "${roms[@]}"; do
    [ -f "${rom}" ] || continue
    cp -v "${rom}" "${STAGE}/components/pc-bios/"
  done
  # Hard requirements — these exact ROMs failed on-device and must ship.
  # bios.bin = SeaBIOS: the firmware 32-bit (X86) VMs boot.
  for req in kvmvapic.bin efi-e1000e.rom efi-e1000.rom efi-virtio.rom vgabios-stdvga.bin bios.bin; do
    [ -f "${STAGE}/components/pc-bios/${req}" ] || { echo "missing ROM ${req}" >&2; exit 1; }
  done

  # VNC keymaps — QEMU's -vnc option refuses to start without the keymap for
  # its keyboard language ("could not find keymap file for language 'en-us'").
  # Ship the full keymap set under the -L datadir (components/pc-bios/keymaps).
  keymap_src=""
  for cand in "${SRC}/qemu/pc-bios/keymaps" "${SRC}/qemu/build-android/pc-bios/keymaps"; do
    if [ -d "${cand}" ] && [ -f "${cand}/en-us" ]; then keymap_src="${cand}"; break; fi
  done
  [ -n "${keymap_src}" ] || { echo "missing QEMU keymaps (en-us)" >&2; exit 1; }
  mkdir -p "${STAGE}/components/pc-bios/keymaps"
  cp -v "${keymap_src}"/* "${STAGE}/components/pc-bios/keymaps/"
  [ -f "${STAGE}/components/pc-bios/keymaps/en-us" ] || { echo "missing keymap en-us" >&2; exit 1; }

  # ustar archive with clean short paths (matches manifest names exactly).
  tar --format=ustar -czf "${OUT}/engine.tar.gz" -C "${STAGE}" components firmware

  python3 - "${STAGE}" "${OUT}/engine-manifest.json" <<'PYEOF'
import hashlib, json, sys, os
stage, out = sys.argv[1], sys.argv[2]
names = [
    "components/qemu-system-aarch64",
    "components/qemu-system-x86_64",
    "components/qemu-system-i386",
    "firmware/QEMU_EFI.fd",
    "firmware/OVMF.fd",
    "firmware/OVMF32.fd",
]
# QEMU option ROMs + keymaps (components/pc-bios/**) — every shipped file is
# verified; walk recursively so keymaps/* are covered too.
bios_dir = os.path.join(stage, "components", "pc-bios")
for root, _dirs, files in os.walk(bios_dir):
    for fn in sorted(files):
        names.append(os.path.relpath(os.path.join(root, fn), stage))
components = []
for name in names:
    path = os.path.join(stage, name)
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    components.append({"name": name, "sha256": h.hexdigest(), "required": True})
manifest = {"engine_version": "qemu-10.2.0-androwin-1", "components": components}
with open(out, "w") as f:
    json.dump(manifest, f, indent=2)
print("wrote", out)
PYEOF

  ls -lh "${OUT}/engine.tar.gz"
  cat "${OUT}/engine-manifest.json"
}

build_zlib
build_libffi
build_pcre2
build_glib
build_pixman
build_libslirp
build_qemu
build_firmware
stage_and_package
echo "==> Engine package ready: ${OUT}/engine.tar.gz"
