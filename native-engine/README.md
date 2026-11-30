# Native Engine — QEMU + UEFI Firmware

This directory holds the native virtualization engine that powers AndroWIN.
Everything here is **built from source** with pinned versions and packaged as
the stage-2 engine package (hash-verified, see `engine-manifest/`).

## Contents (produced by scripts/)

| Path | Produced by | Purpose |
| --- | --- | --- |
| `qemu/` | `scripts/build-qemu.sh` | QEMU sources (pinned tag, e.g. `v10.2.0`) |
| `edk2/` | `scripts/build-firmware.sh` | EDK II UEFI firmware sources (pinned tag) |
| `out/arm64-v8a/` | `scripts/build-qemu.sh` | `qemu-system-aarch64`, `qemu-system-x86_64`, `qemu-system-i386` for Android |
| `out/firmware/` | `scripts/build-firmware.sh` | `QEMU_EFI.fd` (ARM64 guest), `OVMF.fd` (x86 guest) |

## Why a stage-2 package?

Shipping QEMU + firmware inside the APK would make it multi-GB. Instead:

1. **Stage 1** — the APK (UI, scanner, VM manager, installer, native bridge).
2. **Stage 2** — first-launch download of the engine package, verified against
   a signed SHA-256 manifest. Tampered packages are rejected.
3. **Stage 3** — the user's own, legally obtained Windows ISO (never bundled).

## Guest targets

| Guest | QEMU target | Windows | Acceleration |
| --- | --- | --- | --- |
| Windows ARM64 | `aarch64-softmmu` | 11/10 ARM64 | KVM if genuinely available, else TCG |
| Windows x64 | `x86_64-softmmu` | 11/10 x64 | TCG (slower) |
| Windows x86 | `i386-softmmu` | 7 / older | TCG (lighter guests) |

## Licensing

QEMU is **GPL-2.0**. Distributing AndroWIN with QEMU means the corresponding
source (including our modifications/patches in this repo) must be offered to
recipients. EDK II carries its own license terms. See `../LICENSES/THIRD_PARTY.md`.
