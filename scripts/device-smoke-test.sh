#!/usr/bin/env bash
# AndroWIN — physical-device smoke test (Gate 1 of docs/RELEASE.md).
#
# Automates everything that can be automated over adb, and prints a clear
# checklist for the manual steps (Windows boot, input, audio, SMB). Run on the
# build host with a phone connected via USB debugging.
#
# Usage: device-smoke-test.sh <path-to-apk> [engine-tarball]
set -euo pipefail

APK="${1:?usage: device-smoke-test.sh <apk> [engine-tarball]}"
ENGINE_TARBALL="${2:-}"

pass=0; fail=0
step() { printf '\n==> %s\n' "$1"; }
ok()   { printf '  PASS: %s\n' "$1"; pass=$((pass + 1)); }
bad()  { printf '  FAIL: %s\n' "$1"; fail=$((fail + 1)); }

step "Device connectivity"
if ! command -v adb >/dev/null 2>&1; then
  echo "  ERROR: adb not found (install Android platform-tools)" >&2
  exit 1
fi
DEVICES=$(adb devices | awk 'NR>1 && $2=="device"' | wc -l)
if [ "${DEVICES}" -ge 1 ]; then
  ok "${DEVICES} device(s) connected"
  adb shell getprop ro.product.model | sed 's/^/  model: /'
else
  bad "no device in 'adb devices' — enable USB debugging"
  exit 1
fi

step "Device class (arm64, RAM)"
ABI=$(adb shell getprop ro.product.cpu.abi | tr -d '\r')
case "${ABI}" in
  arm64*) ok "ABI ${ABI}" ;;
  *) bad "ABI ${ABI} — arm64-v8a required" ;;
esac
MEM_KB=$(adb shell cat /proc/meminfo | awk '/MemTotal/{print $2}' | tr -d '\r')
if [ "${MEM_KB:-0}" -ge 6000000 ]; then
  ok "RAM $((MEM_KB / 1024 / 1024)) GB"
else
  bad "RAM $((MEM_KB / 1024 / 1024)) GB — 6 GB minimum for a usable VM"
fi

step "Install APK (no root)"
if adb install -r "${APK}"; then
  ok "APK installed"
else
  bad "adb install failed"
  exit 1
fi

step "Launch app"
adb shell am start -n com.androwin/.MainActivity >/dev/null
sleep 3
if adb shell dumpsys activity activities | grep -q "com.androwin"; then
  ok "MainActivity is in the foreground"
else
  bad "activity not found in foreground"
fi

step "Native engine loaded (logcat)"
sleep 1
if adb logcat -d -s androwin-engine:V androwin:V | tail -20 | grep -q .; then
  ok "native engine logging present:"
  adb logcat -d -s androwin-engine:V | tail -5 | sed 's/^/    /'
else
  echo "  WARN: no engine log lines yet (engine package may not be installed)"
fi

if [ -n "${ENGINE_TARBALL}" ]; then
  step "Stage engine package on device"
  adb push "${ENGINE_TARBALL}" /data/local/tmp/engine.tar.zst >/dev/null
  adb shell mkdir -p /data/data/com.androwin/files/engine/components
  # Extraction is done in-app via the engine setup screen (verified install);
  # the push above only stages the file for the manual flow.
  echo "  staged ${ENGINE_TARBALL} — complete verification in-app (Engine setup screen)"
fi

step "KVM probe (informational)"
if adb shell ls /dev/kvm >/dev/null 2>&1; then
  echo "  /dev/kvm exists on this device (app access is still probed at runtime)"
else
  echo "  /dev/kvm absent — QEMU TCG fallback (expected on stock Android)"
fi

step "Manual Gate-1 steps (see docs/RELEASE.md)"
cat <<'EOF'
  [ ] Windows ARM64 Setup boots from an imported ISO
  [ ] Touch + keyboard work inside Windows Setup
  [ ] Full install completes; desktop usable (browser/office)
  [ ] Clean ACPI shutdown -> restart works, qcow2 intact
  [ ] Snapshot save/restore on-device
  [ ] SMB share visible as \\10.0.2.4\qemu
  [ ] Audio audible
  [ ] 24h soak: no leak, no thermal runaway
EOF

printf '\n==> Automated result: %d passed, %d failed\n' "${pass}" "${fail}"
[ "${fail}" -eq 0 ]
