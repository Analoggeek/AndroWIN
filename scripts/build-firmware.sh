#!/usr/bin/env bash
# AndroWIN — build UEFI firmware images (EDK II) for the VM guests.
#   AAVMF-style QEMU_EFI.fd  -> aarch64 guest (Windows ARM64)
#   OVMF.fd                  -> x86_64 guest (Windows x64/x86)
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
FW_SRC="${ROOT}/native-engine/edk2"
OUT="${ROOT}/native-engine/out/firmware"
EDK2_TAG="${EDK2_TAG:-edk2-stable202502}"

echo "==> Building UEFI firmware (${EDK2_TAG})"
mkdir -p "${OUT}"

if [ ! -d "${FW_SRC}/.git" ]; then
  git clone https://github.com/tianocore/edk2.git "${FW_SRC}"
fi
cd "${FW_SRC}"
git fetch --tags
git checkout "${EDK2_TAG}"
git submodule update --init --recursive

# Modern gcc (13/14) trips -Werror pedantry in BaseTools (e.g. EfiRom.c
# const-discard with gcc 14). Keep the warnings visible, but don't let them
# break the firmware build.
sed -i 's/-Werror/-Wno-error/g' BaseTools/Source/C/Makefiles/header.makefile

# Build host-side firmware images with the standard EDK II flow.
# These are guest firmware blobs (not Android binaries), so the host compiler
# is correct here. See docs/BUILD.md for the pinned toolchain requirements.
make -C BaseTools -j"$(nproc)"

# ARM64 guest firmware (QEMU_EFI.fd)
# edksetup.sh references optional vars (PYTHON_COMMAND) without defaults,
# which trips `set -u`; relax nounset for the EDK II build flow.
export PYTHON_COMMAND="${PYTHON_COMMAND:-python3}"
set +u
# shellcheck source=/dev/null
source edksetup.sh
build -a AARCH64 -t GCC5 -p ArmVirtPkg/ArmVirtQemu.dsc -b RELEASE
cp -v Build/ArmVirtQemu*/RELEASE_GCC5/FV/QEMU_EFI.fd "${OUT}/"

# x86_64 guest firmware (OVMF.fd)
build -a X64 -t GCC5 -p OvmfPkg/OvmfPkgX64.dsc -b RELEASE
cp -v Build/OvmfX64*/RELEASE_GCC5/FV/OVMF.fd "${OUT}/"

# 32-bit UEFI guest firmware (OVMF32.fd) — UEFI-only 32-bit install media
# cannot boot under 64-bit OVMF (or SeaBIOS); X86 VMs pick it per media.
# Built with the CLANGDWARF toolchain (clang + lld are preinstalled on the
# runners) so no 32-bit host multilib packages are required.
#
# edk2's CLANGDWARF rules invoke bare tool names (llvm-ar, lld-link, …) but
# Ubuntu's LLVM packages install versioned names (llvm-ar-18). Link the
# unversioned names when missing so the toolchain finds its tools.
link_llvm_tool() {
  local name="$1"
  if ! command -v "${name}" >/dev/null 2>&1; then
    local v
    for v in 20 19 18 17 16; do
      if command -v "${name}-${v}" >/dev/null 2>&1; then
        sudo ln -sf "$(command -v "${name}-${v}")" "/usr/local/bin/${name}"
        break
      fi
    done
  fi
}
for tool in clang clang++ ld.lld lld-link llvm-ar llvm-ranlib llvm-objcopy llvm-objdump llvm-nm; do
  link_llvm_tool "${tool}"
done

build -a IA32 -t CLANGDWARF -p OvmfPkg/OvmfPkgIa32.dsc -b RELEASE
cp -v Build/OvmfIa32*/RELEASE_CLANGDWARF/FV/OVMF.fd "${OUT}/OVMF32.fd"

echo "==> Firmware staged in ${OUT}"
