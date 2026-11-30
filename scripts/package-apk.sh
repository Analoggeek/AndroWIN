#!/usr/bin/env bash
# AndroWIN — signed release build + stage-2 engine package.
#
# Produces:
#   dist/androwin-<version>.apk  (or .aab)
#   dist/engine-<version>-arm64-v8a.tar.zst
#   dist/manifest.json           (SHA-256 of every component — see engine-manifest/)
#
# Signing credentials come from protected environment variables. NEVER commit
# a keystore or keys to the repository.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "${ROOT}"
DIST="${ROOT}/dist"
mkdir -p "${DIST}"

: "${ANDROID_HOME:?Set ANDROID_HOME}"
: "${ANDROWIN_KEYSTORE:?Set ANDROWIN_KEYSTORE (protected env var)}"
: "${ANDROWIN_KEYSTORE_PASSWORD:?Set ANDROWIN_KEYSTORE_PASSWORD}"

echo "==> Verifying dependency hashes first"
./scripts/verify-dependencies.sh

echo "==> Building release APK + AAB"
./gradlew :android-app:assembleRelease :android-app:bundleRelease

echo "==> Packaging engine components"
tar --zstd -cf "${DIST}/engine-0.1.0-arm64-v8a.tar.zst" \
  -C native-engine/out arm64-v8a firmware 2>/dev/null || \
  echo "WARNING: engine components not staged yet (run build-qemu.sh / build-firmware.sh)"

echo "==> Generating manifest.json"
./scripts/verify-dependencies.sh --write-manifest "${DIST}/manifest.json"

echo "==> Done. Outputs in ${DIST}/"
ls -la "${DIST}"
