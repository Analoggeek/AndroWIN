# Development Roadmap — AndroWIN

Rule: **build and validate the hardest part first** (QEMU-on-Android), UI last.

## Milestone 1 — Android QEMU Engine
- Cross-compile QEMU (`aarch64-softmmu`) for Android `arm64-v8a` (Bionic).
- JNI bridge + `QemuController` lifecycle (start/stop/QMP).
- Minimal APK that boots a tiny ARM64 Linux test VM.
- Validate framebuffer rendering, touch, on-screen keyboard.
- Exit criteria: test VM boots on a physical phone, no root.

## Milestone 2 — Real Windows Boot
- Integrate EDK II UEFI firmware (ARM64 first, OVMF for x64 later).
- Attach user-imported Windows ARM64 installation media.
- Boot the real Windows Setup environment.
- Exit criteria: Windows Setup screen renders and accepts input on device.

## Milestone 3 — Windows Installer
- ISO detection (architecture, edition, boot config) + SHA-256 verification.
- QCOW2 disk creation, VirtIO driver attachment (storage/net/GPU/input).
- Installation progress, cancellation, recovery after failure.
- Exit criteria: full Windows install completes and reboots into the desktop.

## Milestone 4 — Desktop Integration
- Display bridge (resolution/scaling/fullscreen), touch→pointer, physical
  keyboard/mouse, clipboard, audio, NAT networking, file transfer/shared folders.
- VM snapshots, save/restore state, clone, import/export.
- Exit criteria: everyday desktop use (browser, office, apps) works on device.

## Milestone 5 — Performance & Compatibility
- KVM detection UX, CPU/RAM governor, thermal management.
- Test matrix: Snapdragon (primary), MediaTek Dimensity, Exynos, Google Tensor;
  Android 10→latest; 4–16 GB RAM classes. See `tests/README.md`.
- Performance dashboard + auto recommendations.
- Exit criteria: documented compatibility report per device class.

## Milestone 6 — Production Release
- Signed release APK + AAB, stage-2 engine package with signed SHA-256 manifest.
- Docs: installation, build instructions, licenses, known limitations.
- Crash reporting, upgrade path, component update manager.
- Exit criteria: clean install from APK on a physical device → working Windows VM.

## Explicit non-goals (all milestones)
- No fake boot animations, no screenshot-simulated Windows, no remote-desktop
  substitute for local virtualization, no bundled Microsoft ISOs.
