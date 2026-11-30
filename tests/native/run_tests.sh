#!/usr/bin/env bash
# AndroWIN — build and run native engine unit tests on the host (Linux).
# Validates the exact code that ships in the APK: JSON parser, QEMU argument
# builder, and the QMP client against a fake QEMU QMP server. No Android SDK
# required — a C++20 compiler is enough.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
SRC="${ROOT}/android-app/src/main/cpp"
OUT="${ROOT}/build/native-tests"
mkdir -p "${OUT}"

echo "==> Compiling native tests"
g++ -std=c++20 -Wall -Wextra -Werror \
  -I "${SRC}" \
  "${ROOT}/tests/native/test_engine.cpp" \
  "${SRC}/vm_config.cpp" \
  "${SRC}/qmp_client.cpp" \
  "${SRC}/iso_inspector.cpp" \
  -o "${OUT}/test_engine" \
  -pthread

echo "==> Generating synthetic test ISOs"
ISO_DIR="${OUT}/isos"
mkdir -p "${ISO_DIR}"
python3 "${ROOT}/tests/native/make_test_iso.py" "${ISO_DIR}/arm64.iso" BOOTAA64.EFI AA64
python3 "${ROOT}/tests/native/make_test_iso.py" "${ISO_DIR}/x64.iso" BOOTX64.EFI 8664
python3 "${ROOT}/tests/native/make_test_iso.py" "${ISO_DIR}/x86.iso" BOOTIA32.EFI 14C
python3 "${ROOT}/tests/native/make_test_iso.py" "${ISO_DIR}/namefallback.iso" BOOTAA64.EFI 0
python3 "${ROOT}/tests/native/make_test_iso.py" "${ISO_DIR}/noloader.iso" --no-boot-loader
printf 'not an iso at all' > "${ISO_DIR}/garbage.iso"

echo "==> Running"
"${OUT}/test_engine" "${ISO_DIR}"
