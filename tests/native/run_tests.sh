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
  "${SRC}/vm_snapshot.cpp" \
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
python3 "${ROOT}/tests/native/make_test_iso.py" "${ISO_DIR}/bios-only.iso" --no-boot-loader --catalog bios
python3 "${ROOT}/tests/native/make_test_iso.py" "${ISO_DIR}/dual.iso" BOOTX64.EFI 8664 --catalog dual
python3 "${ROOT}/tests/native/make_test_iso.py" "${ISO_DIR}/efi-sectioned.iso" --no-boot-loader --catalog efi-sectioned
printf 'not an iso at all' > "${ISO_DIR}/garbage.iso"

echo "==> Building module tests (sha256, manifest verifier, input bridge, perf sampler)"
g++ -std=c++20 -Wall -Wextra -Werror \
  -I "${SRC}" \
  "${ROOT}/tests/native/test_modules.cpp" \
  "${SRC}/sha256.cpp" \
  "${SRC}/manifest_verifier.cpp" \
  "${SRC}/input_bridge.cpp" \
  "${SRC}/perf_sampler.cpp" \
  "${SRC}/audio_pipe.cpp" \
  "${SRC}/diagnostics.cpp" \
  -o "${OUT}/test_modules" \
  -pthread

echo "==> Generating Python hashlib cross-check blob"
WORK="${OUT}/work"
mkdir -p "${WORK}"
python3 -c "
import hashlib, pathlib
work = pathlib.Path('${WORK}')
blob = bytes((i * 37 + 11) % 256 for i in range(100_000))
(work / 'testblob.bin').write_bytes(blob)
(work / 'testblob.sha256').write_text(hashlib.sha256(blob).hexdigest())
"

echo "==> Building display bridge tests (RFB/VNC client)"
g++ -std=c++20 -Wall -Wextra -Werror \
  -I "${SRC}" \
  "${ROOT}/tests/native/test_display.cpp" \
  "${SRC}/rfb_client.cpp" \
  -o "${OUT}/test_display" \
  -pthread

echo "==> Starting fake VNC servers"
PORT1=$((20000 + $$ % 10000))
PORT2=$((PORT1 + 1))
python3 "${ROOT}/tests/native/fake_vnc_server.py" "${PORT1}" 64 48 &
FAKE1=$!
python3 "${ROOT}/tests/native/fake_vnc_server.py" "${PORT2}" 64 48 --shift &
FAKE2=$!
trap 'kill ${FAKE1} ${FAKE2} 2>/dev/null || true' EXIT
sleep 1

echo "==> Running"
"${OUT}/test_engine" "${ISO_DIR}"
"${OUT}/test_modules" "${WORK}"
"${OUT}/test_display" "${PORT1}" "${PORT2}"
