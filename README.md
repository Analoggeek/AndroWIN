# AndroWIN — Windows Virtualization Platform for Android

**AndroWIN** (implementation of the *DroidWindows OS* blueprint) is an Android application
that lets users create, install, boot and operate **Windows virtual machines locally** on
compatible ARM64 Android smartphones — a portable Windows PC inside your phone.

> **Honest scope:** this is a *real local virtualization platform* built on QEMU —
> not a Windows-themed launcher, not a remote-desktop client, and not a fake boot
> animation. Windows boots only when a real VM actually boots it. See
> [docs/LIMITATIONS.md](docs/LIMITATIONS.md) for what Android physically can and cannot do.

**Quick links:** 🌐 [Website](https://analoggeek.github.io/AndroWIN/) ·
📦 [Download v0.3.10 APK](https://github.com/Analoggeek/AndroWIN/releases/latest) ·
📖 [Build guide](docs/BUILD.md) · 🧪 [Release gates](docs/RELEASE.md)

---

## What this project does

| Capability | Approach |
| --- | --- |
| Windows 11 / 10 **ARM64** (primary target) | QEMU `aarch64-softmmu`, KVM when genuinely available, TCG fallback |
| Windows 11 / 10 **x64**, Windows 7 x86 (optional) | QEMU `x86_64-softmmu` / `i386-softmmu` TCG emulation (slower) |
| UEFI boot | EDK II firmware (AAVMF-style for ARM64, OVMF for x86) |
| Virtual disks | QCOW2 / RAW, snapshots, backup & restore |
| Desktop experience | Native display/input bridge (touch, keyboard, mouse, on-screen keyboard), audio, NAT networking |
| Installation | Import a **legally obtained** Windows ISO (never bundled), verify hash, guided VM creation |
| Root | **Not required.** Optional root may expose extra diagnostics only |

## Repository layout

```
AndroWIN/
├── android-app/            # Kotlin + Jetpack Compose application (UI, VM manager, installer)
│   └── src/main/
│       ├── java/com/androwin/   # App modules (hardware scan, VM, installer, storage…)
│       └── cpp/                 # JNI bridge + native engine controller (C/C++)
├── native-engine/          # QEMU + firmware build integration (see its README)
├── scripts/                # Build & packaging automation
├── engine-manifest/        # Signed component manifest template (engine, firmware, drivers)
├── tests/                  # Hardware / virtualization / installation test matrix
├── LICENSES/               # Third-party license notes (QEMU is GPL-2.0!)
└── docs/                   # Architecture, build guide, roadmap, limitations
```

## Build at a glance

Full guide: [docs/BUILD.md](docs/BUILD.md).

1. Build host: Ubuntu 24.04 x86_64, 32 GB RAM, 100 GB free, Android SDK + NDK (pinned), CMake, Ninja, Meson.
2. `scripts/build-qemu.sh` — cross-compile QEMU for Android `arm64-v8a` host with
   guest targets `aarch64-softmmu`, `x86_64-softmmu`, `i386-softmmu`.
3. `scripts/build-firmware.sh` — build EDK II UEFI firmware images.
4. `scripts/build-android.sh` — assemble the APK with the native engine wired via JNI.
5. `scripts/package-apk.sh` — signed release APK / AAB + engine package with SHA-256 manifest.

## Current status (v0.3.10 — engineering preview)

| Area | State |
| --- | --- |
| Native engine (QEMU lifecycle, QMP, argv builder) | ✅ implemented, host-tested |
| Display bridge (RFB/VNC client → Android Bitmap) | ✅ implemented, host-tested |
| Input bridge (touch/keyboard/mouse/wheel/clipboard) | ✅ implemented, host-tested |
| ISO detection (ISO 9660/El Torito/PE) | ✅ implemented, host-tested |
| Snapshots, SMB shared folders, audio pipe | ✅ implemented, host-tested |
| Security (SHA-256 manifest verification) | ✅ implemented, host-tested |
| Diagnostics engine (KVM/engine/firmware/storage) | ✅ implemented, host-tested |
| Resource governor (85% CPU/memory budget — QEMU balloon + throttle) | ✅ implemented |
| Android UI — full redesign (dashboard grid, design system) | ✅ implemented, CI-built APK |
| Crash hardening (SDK-safe probes, Error-safe handlers, auto-restart guard) | ✅ shipped in v0.3.1 |
| Start-error guidance (pre-flight missing-component list + error-code mapping) | ✅ shipped in v0.3.10 |
| Engine setup: verified download + install flow (extract, SHA-256 manifest, firmware install) | ✅ shipped in v0.3.10 |
| Host test suites (`tests/native/run_tests.sh`) | ✅ 257 checks, 0 failures (CI) |
| Website ([analoggeek.github.io/AndroWIN](https://analoggeek.github.io/AndroWIN/)) | ✅ live |
| **Physical-device validation (engine build + Windows boot)** | ⏳ requires build host + phone — see [docs/RELEASE.md](docs/RELEASE.md) |

## Development roadmap

Six milestones — details in [docs/ROADMAP.md](docs/ROADMAP.md):

1. **M1** Android QEMU engine + JNI bridge + tiny ARM64 test VM boots.
2. **M2** UEFI firmware + real Windows ARM64 installation media boots.
3. **M3** Windows installer: ISO detection, QCOW2 creation, install recovery.
4. **M4** Desktop integration: display, touch/keyboard/mouse, audio, networking.
5. **M5** Performance & compatibility across Snapdragon / MediaTek / Exynos / Tensor.
6. **M6** Production release: signed APK/AAB, engine installer, docs, license compliance.

**Rule of the project:** every button works, every download is verified, every feature
is real or clearly marked unsupported. The project is *not* complete until a real
Windows VM has booted on a physical Android device.

## Legal

- Windows ISOs are **never** redistributed. Users supply their own licensed media.
- QEMU is **GPL-2.0**: source-distribution obligations apply. See [LICENSES/THIRD_PARTY.md](LICENSES/THIRD_PARTY.md).
