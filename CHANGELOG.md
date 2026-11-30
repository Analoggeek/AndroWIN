# Changelog

All notable changes to AndroWIN are documented here.

## [Unreleased] — 0.2.0 (Resource governance, physical input, release pipeline)

### Added
- **Resource Governor (85% budget)**: QMP memory balloon (`virtio-balloon-pci`)
  + HMP `cpu_throttle`, driven by a 5 s telemetry loop in the foreground
  service — holds host utilisation under 85% and releases when pressure clears
- **Physical keyboard & mouse**: Bluetooth/USB keyboards type into the guest
  (Unicode + special keysyms), mouse hover moves the remote cursor, scroll
  wheel maps to RFB wheel buttons
- **APK release pipeline** (`release-apk.yml`): Gradle build on CI, debug APK
  attached to every `v*` release
- **Website** (`site/`): GitHub Pages product site with concept visuals,
  honest status and the performance story

### Fixed
- `build-qemu.sh` configure flags validated against real QEMU v10.2.0 source
  (`--meson-cross-file` does not exist — sysroot/API flags moved to
  `--extra-cflags/--extra-ldflags`)
- Native library now compiles `vm_snapshot.cpp`, `audio_pipe.cpp`,
  `diagnostics.cpp` (previously missing from CMakeLists — link error)

## [Unreleased] — 0.1.0 (Milestone 1–4 code complete)

### Added

**Native engine (C++20, all host-tested):**
- QEMU lifecycle controller: real fork/exec, ACPI powerdown → SIGTERM → SIGKILL
  escalation, live QMP status refresh, honest error codes
- QMP client (AF_UNIX): capabilities negotiation, command/reply matching,
  interleaved-event queue, coalesced-read buffering
- VmConfig → QEMU argv builder for aarch64/x86_64/i386 (KVM/TCG honesty,
  loopback VNC, SMB share, per-arch audio devices)
- RFB/VNC display client: 3.8 handshake, raw/copyrect/desktop-size, input
- ISO inspector: ISO 9660 + El Torito + PE machine parsing (ARM64/x64/x86)
- Input bridge: touch→absolute pointer, scroll wheel, Android keycode→QEMU
  QKeyCode map
- Snapshot manager: QMP atomic save/load/delete + `info snapshots` parsing
- Audio pipe: thread-safe ring (oldest-drops-first) + canonical WAV writer
- Security: self-contained SHA-256, engine manifest verifier (tamper-proof)
- Diagnostics: KVM/engine/firmware/storage/manifest checks (ok/warn/fail)
- Perf sampler: /proc + thermal telemetry with wall-clock normalization

**Android app (Kotlin + Compose) — all 12 planned screens:**
- Dashboard with hardware scanner (dual KVM probe: Kotlin + native)
- 5-step Windows installation wizard (SAF ISO import, safe resource limits)
- VM manager (real registry: start/shutdown/delete, snapshots, engine status)
- Desktop viewer (~30 FPS render loop, sticky-modifier keyboard toolbar)
- Performance monitor, storage manager, ISO library, troubleshooting center,
  settings (persisted), engine setup (download + mandatory hash verification)

**Tooling:**
- Build scripts: QEMU cross-compile (Meson Bionic cross-file), EDK II
  firmware, signed packaging, dependency verification
- CI: native test suites + shellcheck on every push
- Host test harness: 248 checks across 3 suites (fake QEMU/VNC servers,
  synthetic ISOs, Python hashlib cross-checks)

### Known limitations
- QEMU engine not yet cross-compiled/validated on a physical device (Gate 1
  of docs/RELEASE.md) — engine entry points fail honestly until then
- Live audio feeds through the wav capture path until the custom audiodev
  lands; display requires the engine package to be installed first
