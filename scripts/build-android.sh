#!/usr/bin/env bash
# AndroWIN — build the Android application (debug APK).
# Prerequisites: Android SDK + pinned NDK, JDK 17 (docs/BUILD.md).
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "${ROOT}"

: "${ANDROID_HOME:?Set ANDROID_HOME (docs/BUILD.md)}"

echo "==> Building AndroWIN Android app (debug)"
./gradlew :android-app:clean
./gradlew :android-app:assembleDebug

echo "==> Output:"
find android-app/build/outputs -type f \( -name "*.apk" -o -name "*.aab" \)
