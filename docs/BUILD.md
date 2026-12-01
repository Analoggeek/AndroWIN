# Build Guide — AndroWIN

## 1. Build host requirements

| Item | Requirement |
| --- | --- |
| OS | Ubuntu 24.04 LTS x86_64 (recommended) |
| RAM | 32 GB recommended |
| Storage | 100 GB free |
| CPU | 8+ cores |
| JDK | OpenJDK 17 |
| Android SDK | via Android Studio SDK Manager |
| Android NDK | pinned version (example: `27.2.12479018`) — pin it, never auto-upgrade |
| Tools | CMake, Ninja, Meson, Python 3, Git, clang/lld |

```bash
sudo apt update
sudo apt install -y \
  git build-essential clang lld \
  cmake ninja-build meson \
  python3 python3-pip python3-venv \
  pkg-config autoconf automake libtool \
  flex bison gettext \
  libglib2.0-dev libpixman-1-dev \
  zlib1g-dev libslirp-dev \
  libffi-dev libfdt-dev \
  libusb-1.0-0-dev libcap-ng-dev \
  libepoxy-dev libdrm-dev \
  unzip zip wget curl \
  openjdk-17-jdk

export ANDROID_HOME="$HOME/Android/Sdk"
export ANDROID_SDK_ROOT="$ANDROID_HOME"
export ANDROID_NDK_HOME="$ANDROID_HOME/ndk/27.2.12479018"
export PATH="$ANDROID_HOME/platform-tools:$ANDROID_HOME/cmdline-tools/latest/bin:$PATH"
```

## 2. Build order

```bash
# 1) QEMU native engine (most demanding step)
./scripts/build-qemu.sh

# 2) UEFI firmware
./scripts/build-firmware.sh

# 3) Verify component hashes
./scripts/verify-dependencies.sh

# 4) Android app (debug)
./scripts/build-android.sh

# 5) Signed release + engine package
./scripts/package-apk.sh
```

## 3. QEMU engine notes

- Source: pinned QEMU release (see `native-engine/README.md`), built from
  `native-engine/qemu/`.
- **Configure flags are validated against the pinned QEMU source**
  (`configure` + `scripts/meson-buildoptions.sh`). QEMU rejects unknown
  options with `ERROR: unknown option` — notably there is no
  `--meson-cross-file`; QEMU generates its own `config-meson.cross` from
  `--cross-prefix/--cc/--cxx/--extra-cflags/--extra-ldflags` (the Android
  sysroot/API-level flags travel through `--extra-cflags/--extra-ldflags`;
  see `native-engine/meson/android-aarch64-cross.txt.in` for the equivalent
  meson settings).
- Host ABI: `arm64-v8a` (one host package contains **all** guest targets).
- Guest targets: `aarch64-softmmu`, `x86_64-softmmu`, `i386-softmmu`.
- **Critical:** a desktop `./configure && ninja` command does *not* produce
  Android binaries. Android uses Bionic — the production build needs Android
  cross-compilation settings, NDK sysroot headers and patches for unsupported
  host APIs. `scripts/build-qemu.sh` encodes the intended flow and must be
  validated on physical hardware before release.
- Note: some upstream QEMU source hosts may need a mirror or vendored tarball in
  restricted build environments.

## 4. Gradle configuration

- `compileSdk = 36`, `minSdk = 28`, `targetSdk = 28` (deliberate — see CHANGELOG 0.3.7: Android 10+ blocks execve() of downloaded binaries for apps targeting 29+; the downloaded QEMU engine must be executable), single ABI `arm64-v8a`.
- NDK build via CMake → `libandrowin.so` (see `android-app/src/main/cpp/CMakeLists.txt`).
- Dependencies pinned in `android-app/build.gradle.kts`; verify against your AGP/Kotlin.

## 5. Signing

```bash
keytool -genkeypair \
  -keystore androwin-release.jks \
  -alias androwin \
  -keyalg RSA -keysize 4096 -validity 10000
```

Configure Gradle signing from **protected environment variables**. Never commit
the keystore or credentials.

## 6. Outputs

| Artifact | Where |
| --- | --- |
| Debug APK | `android-app/build/outputs/apk/debug/` |
| Release APK / AAB | `android-app/build/outputs/apk/release/`, `.../bundle/release/` |
| Native libs | `arm64-v8a/libandrowin.so` inside the APK |
| Engine package | `dist/engine-<version>-arm64-v8a.tar.zst` + `manifest.json` (SHA-256) |

## 7. Reproducibility

- Pin NDK, QEMU tag, EDK II tag, and Gradle plugin versions.
- `scripts/verify-dependencies.sh` re-verifies every downloaded component against
  `engine-manifest/manifest.template.json` before packaging.

## 8. Engine package (current pipeline)

`scripts/build-engine-package.sh` builds everything the app needs to run VMs:

1. **Deps for aarch64-linux-android29** (NDK r27c): zlib, libffi, pcre2,
   glib 2.78, pixman 0.43, libslirp 4.9 → installed under
   `native-engine/out/deps/`.
2. **QEMU v10.2.0** (TCG; `aarch64/x86_64/i386-softmmu`; capstone disabled;
   slirp/pkg-config deps from step 1) → `native-engine/out/src/qemu/build-android/`.
3. **UEFI firmware** via `scripts/build-firmware.sh` (EDK II, host compiler) →
   `QEMU_EFI.fd` + `OVMF.fd`.
4. **Package + manifest**: `native-engine/out/engine.tar.gz` (ustar, layout
   `components/qemu-system-*` + `firmware/*.fd`) and
   `native-engine/out/engine-manifest.json` with **real SHA-256 hashes**:

```json
{
  "engine_version": "qemu-10.2.0-androwin-1",
  "components": [
    {"name": "components/qemu-system-x86_64", "sha256": "…", "required": true},
    {"name": "firmware/OVMF.fd", "sha256": "…", "required": true}
  ]
}
```

The `.github/workflows/engine-package.yml` workflow (manual dispatch) runs the
script on ubuntu-latest and can attach both files to any release
(`release_tag` input). The app's **Engine setup** screen downloads the assets
from `releases/latest/download/`, extracts, verifies every component against
the manifest (native ManifestVerifier), and installs firmware — packages that
fail verification are deleted.

> Format note: the package is `.tar.gz` (not `.tar.zst`) so the app can
> extract it with platform APIs only — no extra decompressor shipped.
