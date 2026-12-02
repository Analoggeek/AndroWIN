# Changelog

All notable changes to AndroWIN are documented here.

## [0.3.23] - 2026-12-02
### Fixed
- **Windows 7 x86 BIOS installs no longer require the OVMF UEFI firmware
  package to start.** The start pre-flight demanded OVMF.fd for every x86
  VM even though BIOS guests boot from the SeaBIOS ROM bundled with the
  engine package. The pre-flight now matches the engine's firmware
  matrix exactly: x86 BIOS → bundled SeaBIOS (components/pc-bios/bios.bin),
  x86 UEFI-32 → OVMF32.fd, x64 BIOS → SeaBIOS, x64 UEFI → OVMF.fd,
  ARM → QEMU_EFI.fd. (Contributed by @Analoggeek.)

## [0.3.22] - 2026-11-30
### Fixed
- **The RFB display endpoint is now ALWAYS served.** A config whose
  vnc_display was missing or non-numeric used to make the engine skip
  -vnc entirely: the VM ran (QMP answered, "started") while the viewer
  saw a permanently black "display not up" screen. vnc_display now
  normalizes to display 0 everywhere (config migration, engine default,
  argument builder).
### Added
- The viewer's diagnostics now include engine liveness via the QMP unix
  socket ("ALIVE" = the engine runs but serves no display vs "DEAD" = it
  exited after start), completing the one-screenshot diagnosis.

## [0.3.21] - 2026-11-30
### Fixed
- The viewer now reads the **persisted per-VM engine logs** (`<qmp>.log`
  files that survive app restarts and carry QEMU's own startup errors) —
  the previous in-process tail went empty whenever the engine had been
  started in an earlier session, hiding the real reason.
### Added
- The waiting screen now shows the complete picture: engine installed
  yes/no, UEFI firmware present yes/no, whether anything is LISTENING on
  port 5900 (VM running vs not), the sticky Start result, and the real
  engine log — a screenshot of the viewer now diagnoses everything.

## [0.3.20] - 2026-11-30
### Fixed
- The desktop viewer no longer clobbers the VM start result: the exact
  start message (missing engine/firmware, media refusal, spawn errors)
  stays visible on every retry cycle instead of being overwritten after a
  second.
### Added
- Start buttons for every VM right inside the viewer (works with multiple
  VMs), plus explicit status for the no-VMs case ("create one in the
  wizard") and a clear explanation when the engine log is empty (the
  engine was never launched this session).

## [0.3.19] - 2026-11-30
### Added
- **Self-diagnosing desktop viewer**: when the display endpoint is down the
  viewer shows the engine's own log (QEMU stderr) so a screenshot reveals
  the exact reason, and probes the RFB display range (5900-5903) instead of
  assuming display 0.
- **One-tap recovery**: with a single VM the viewer starts it automatically
  when the display is not up — open the viewer and the VM boots.
### Changed
- The VM start flow (migration, boot-mode stamp/refusal, pre-flight, engine
  spawn, keep-alive service) is now one shared function used by both the VM
  manager and the viewer.

## [0.3.18] - 2026-11-30
### Changed
- **Boot chain rebuilt on the proven Android QEMU formula** (from a study of
  Limbo, the reference Android QEMU app, and SeaBIOS/QEMU boot behavior):
  - x86/x64 machines are now i440FX (`pc`) instead of Q35 — Q35 has no IDE
    controller (SATA/AHCI only), and the AHCI CD path is exactly where
    SeaBIOS showed "No bootable device".
  - Install media attaches as `-drive index=2,if=ide,media=cdrom` (the
    ide1-cd0 ATAPI path SeaBIOS has booted for 30 years).
  - The guest disk attaches as an IDE disk — Windows setup sees it with
    zero extra drivers (virtio-blk needed a driver disk before).
  - ARM64 keeps the virt machine + virtio devices (no IDE on `virt`).

## [0.3.17] - 2026-11-30
### Fixed
- El Torito catalogs whose initial entry is non-bootable (0x00) but carry
  bootable SECTIONS are now read correctly — the catalog terminator only
  applies past the initial entry. UEFI-only media built that way was
  previously misread as unbootable.
- The classifier no longer gives up on odd media: when the catalog carries
  no evidence, X64 and ARM64 VMs default to UEFI and X86 VMs default to
  SeaBIOS; "unsupported" is reserved for physically impossible pairs.
- 32-bit-only UEFI media on an X64 VM now boots with OVMF32 (was: OVMF X64
  which cannot run BOOTIA32.EFI).
### Added
- **Manual boot-mode pin** on every VM ("Boot:" button): Auto -> BIOS
  (SeaBIOS) -> UEFI x64 (OVMF) -> UEFI x86 (OVMF32) -> Auto. A pin is
  never auto-restamped — the user always has the final say on firmware.
- Boot diagnostics: Start reports exactly which firmware boots the media
  ("Booting 'x.iso' with UEFI x64 (OVMF) (auto)").

## [0.3.16] - 2026-11-30
### Fixed
- **Boot failure on UEFI-only ISOs ("No bootable device").** The boot-mode
  classifier now reads the El Torito boot CATALOG (BIOS + UEFI entries, both
  default and sectioned) instead of only scanning for an EFI loader file —
  UEFI-only media whose loader lives inside the boot image, and dual-media
  (BIOS + UEFI) ISOs, are classified correctly and boot with the right
  firmware.
- Media that can never boot a VM (x64-UEFI ISO on an X86 VM, x86 ISO on an
  ARM64 VM) is refused loudly at Start and in the wizard with exact fix
  steps, instead of a dead "No bootable device" screen.

## [Unreleased]

## [0.3.15] — 2026-12-02 (Fix: firmware matched to the install media — every ISO flavor boots)

- **Fixed: "No bootable device" with UEFI-only install media.** SeaBIOS cannot
  boot UEFI-only ISOs (no BIOS boot catalog → no CD boot entry). The firmware
  is now chosen from the media: BIOS media boots SeaBIOS, UEFI-only 32-bit
  media boots the new **OVMF32** (32-bit UEFI, added to the engine package),
  UEFI media boots OVMF. VMs created before this release are inspected on
  their first Start and stamped automatically.
- The setup wizard now refuses to create a VM whose architecture does not
  match the imported ISO (same guard the Attach ISO flow has).

## [0.3.14] — 2026-12-02 (Fix: ISO booting — install media attachable, CD boots first)

- **Fixed: the install ISO now actually boots.** The CD drive is first in the
  boot order (`-boot order=d`), so "Press any key to boot from CD" and the
  Windows setup appear instead of "No bootable device".
- **New: "Attach ISO"** — a VM without install media shows its state ("Install
  media: none — VM has nothing to boot") and an Attach ISO button that
  imports, inspects and attaches a Windows ISO without re-creating the VM.
  ISOs whose architecture does not match the VM are refused with guidance
  (e.g. x64 media needs an X64 VM).
- Starting a VM without install media now says so in the result message.

## [0.3.13] — 2026-12-02 (Fix: VM stays running, display shows the guest, no startup errors)

- **Fixed: VMs no longer "auto-stop" in the background.** The foreground
  service that keeps the engine alive was implemented but never started —
  Android could stop the app (and its engine) while a VM ran. It now starts
  with the first VM and stops when the last one shuts down, with a partial
  wake lock so emulation continues with the screen off.
- **Fixed: 32-bit (X86) VMs now boot.** They were given the 64-bit OVMF UEFI
  firmware, which cannot execute on qemu-system-i386 (no long mode) — the
  guest never initialized its display ("Guest has not initialized the
  display (yet)"). X86 VMs now boot SeaBIOS (shipped in the engine package)
  with a qemu32 CPU (also removes the TCG ".lm" warning spam).
- **Fixed: "Failed to get write lock" on Start.** An engine orphaned by app
  death kept the disk locked. Every start now cleans up the VM's previous
  engine (PID-verified, never a recycled PID) and records its own PID.
- **Fixed: deleting a running VM left an orphan engine** — it is killed first.
- **Desktop viewer is fullscreen** — system bars hidden; in landscape the
  guest screen uses the full window.
- **Troubleshooting: the KVM check reports OK** ("running on TCG — normal on
  stock Android") instead of a warning; TCG is the expected mode.

## [0.3.12] — 2026-12-02 (Fix: guest screen shows instead of "Display output is not active")

- **Fixed: x86 VMs now use standard VGA (Bochs VBE) instead of virtio-vga.**
  OVMF can leave the virtio-gpu scanout unconnected, in which case QEMU draws
  its own "Display output is not active." placeholder instead of the guest.
  Standard VGA is the display path OVMF lights up at firmware init — the UEFI
  boot screen and Windows setup now appear in the desktop viewer.

## [0.3.11] — 2026-12-02 (Fix: desktop viewer connects to the live VM display)

- **Fixed: the desktop viewer kept a stale "could not reach the VM display"
  error.** It tried the VNC endpoint exactly once, the moment the screen
  opened — if the VM was still starting (or started afterwards) the error
  latched forever. The viewer now retries every 1.5 s until the display
  answers, then renders live frames. With the engine running, the guest
  screen (UEFI / Windows setup) appears on the phone.

## [0.3.10] — 2026-12-02 (Fix: engine missing VNC keymaps)

- **Fixed: engine package now ships QEMU's VNC keymaps** (`components/pc-bios/keymaps/`,
  full set incl. `en-us`). Without them `-vnc` refused to start ("could not find
  keymap file for language 'en-us'") and the engine exited before its control
  socket came up. Every keymap file is covered by the install manifest.

## [0.3.9] — 2026-12-01 (Fix: engine missing QEMU option ROMs)

- **Fixed: engine package now ships QEMU's option ROMs** (`components/pc-bios`:
  `kvmvapic.bin`, `efi-*.rom`, `vgabios-*.bin`, `pxe-*.rom`, …). Without them
  the engine aborted at init ("failed to find romfile `efi-e1000e.rom`") and
  its control socket never came up — the repeated "QMP channel failed" error.
  The launcher passes `-L <components>/pc-bios` so the ROMs are found on every
  device path, and every ROM file is covered by the install manifest.
- **Fixed: engine death during QMP negotiation is no longer misreported** — a
  process that exits after its socket is listening is caught by a grace-period
  re-check and reports error -6 instead of a misleading -4.

## [0.3.8] — 2026-12-01 (Fix: QMP channel + diagnosable engine startup)

- **Fixed: stale QMP socket poisoned every retry** — after an unclean stop the
  socket file stayed behind, QEMU's next bind failed and new connects got
  ECONNREFUSED forever. The socket is now removed before every spawn.
- **Fixed: QMP connect retries reused one socket fd** — after a failed
  connect(2) a socket can stay in an error state and refuse further connects.
  Each retry now opens a fresh socket.
- **Fixed: engine deaths were invisible** — start now watches the engine
  process while waiting for QMP and reports `-6` ("engine exited before its
  control socket came up") instead of a misleading QMP timeout.
- **Engine stderr is captured** to a per-VM log file, and start failures
  (-3/-4/-6) now show the **engine log tail** in the app — the exact QEMU
  error is visible without adb.

## [0.3.7] — 2026-12-01 (Fix: VM actually starts — engine execution on Android)

- **Fixed: Android refused to execute the engine** — since Android 10, apps
  targeting API 29+ cannot `execve()` binaries from their data directory
  (SELinux W^X). AndroWIN's engine is a *downloaded* QEMU binary, so the app
  now targets **API 28** — the same deliberate choice Termux makes for exactly
  this reason. `minSdk` follows to 28 ("Android 9+").
- **Fixed: start errors were squashed to -1** — the controller now passes the
  engine's real error codes through (-2 config, -3 spawn/exec, -4 QMP, -5
  disk) so the UI's actionable messages actually appear.
- **Fixed: exec failures are now detected precisely** — spawn reports the
  child's exec errno over a CLOEXEC pipe, so "binary would not start" (-3)
  is never mislabelled as "QMP channel failed" (-4).
- **Old VMs migrate automatically** — configs written by earlier versions get
  `emulator_path`, `vnc_display` and `disk_bytes` injected on start; no need
  to recreate VMs.

## [0.3.6] — 2026-12-01 (Fix: engine diagnostics + versioned naming)

- **Fixed: Troubleshooting's `manifest.verify` false failure** — the check
  resolved manifest names (`components/…`, `firmware/…`) against
  `engine/components/` instead of the package root, so every component looked
  missing ("hash mismatch or missing component") even though the installed
  engine was fine. It now verifies against the same package root the installer
  uses, and the QEMU presence check accepts the package (`components/`) layout.
- **Naming: "debug" is gone** — the release APK is now named after the
  version (`AndroWIN-v0.3.6.apk` instead of `AndroWIN-debug.apk`), and the
  website no longer calls it a "Debug build".
- **The app now shows its version**: the header title (AndroWIN v0.3.6), the
  header subtitle (every screen) and Settings → About use the real
  `versionName` from the installed package (the old hardcoded "0.1.0" is gone).

## [0.3.5] — 2026-12-01 (Fix: VM start path end-to-end)

- **Fixed: engine binaries were not executable** — the tar extractor produced
  0600 files, so `execvp` failed with EACCES at spawn. The extractor now
  honours the tar mode field (with a `components/` fallback + belt-and-braces
  chmod after verification).
- **Fixed: the emulator path was never resolved** — spawn only searched
  `$PATH` (or the unused `ANDROWIN_QEMU_DIR` env). VM configs now carry
  `emulator_path` pointing straight at the verified engine package.
- **Fixed: the virtual disk was never created** — configs referenced a disk
  image nothing ever created and QEMU exited instantly. The wizard now creates
  a raw sparse image up-front; start recreates it if missing and fails with an
  actionable `-5` error instead of hanging.
- **Fixed: Start/Stop ran on the UI thread** — the multi-second QMP
  negotiation blocked input dispatch until the system killed the app
  ("crash on start"). Start/Stop now run on a background thread.
- **Fixed: the desktop viewer never connected** — `displayConnect` was never
  called. The viewer now connects to the VM's loopback RFB endpoint
  (127.0.0.1:5900) and reports honestly when the VM display is unreachable.
- **Fixed: QEMU got no VNC endpoint** — `vnc_display` was never written into
  configs (native default disables RFB). Configs now set it to 0.
- Virtual disks are raw sparse images (`format=raw`, thin-provisioned — no
  qemu-img dependency on-device); UI wording updated to match.

## [0.3.4] — 2026-11-30 (Fix: engine package extraction)

- **Fixed: engine package extraction** — the in-app `extractTarGz` reader skipped
  the data blocks *twice* (once while copying the entry, once as "padding"),
  desynchronising the tar stream so only the first entry extracted. Every
  component then verified as `present: false` and the download was rejected.
  The skip now covers only the 512-byte padding. A freshly built,
  self-consistent `engine.tar.gz` + `engine-manifest.json` pair
  (qemu-10.2.0-androwin-1) is attached to v0.3.4 so the pre-filled
  `releases/latest/download/…` URLs keep working.
- Troubleshooting's `manifest.verify` check reads the same manifest path as
  Engine setup (`engine/manifest.json`); its warning appears only before the
  manifest has been downloaded.

## [0.3.3] — 2026-11-30 (Engine setup: real download + install flow)

### Added
- **Engine package pipeline** (`scripts/build-engine-package.sh` +
  `.github/workflows/engine-package.yml`): cross-builds the engine
  dependencies (zlib, libffi, pcre2, glib, pixman, libslirp) and QEMU v10.2.0
  for aarch64-linux-android29, builds UEFI firmware via
  `scripts/build-firmware.sh`, and packages `engine.tar.gz` +
  `engine-manifest.json` (real SHA-256 hashes) as release assets.
- **Engine setup now really installs**: DownloadManager extracts the
  .tar.gz package (path-sanitised ustar extractor), verifies every component
  against the manifest with the native ManifestVerifier, and only then
  installs guest firmware into the firmware store. Verified-only rule kept:
  failed packages are deleted.
- Engine setup URLs pre-filled with the release asset defaults
  (…/releases/latest/download/engine.tar.gz + engine-manifest.json).
- Firmware status shows both `QEMU_EFI.fd` and `OVMF.fd`.

### Fixed
- `scripts/build-firmware.sh` now initialises EDK II submodules recursively
  (ArmVirtQemu needs berkeley-softfloat-3 etc.).

## [0.3.2] — 2026-11-30 (Start-error guidance)

### Fixed
- **"Start per click ye error aa jata h" (user-reported)**: the cryptic
  "Start failed (code N) — engine package missing or config invalid" is gone.
  Start now runs a **pre-flight check** and lists exactly what is missing
  (QEMU engine binary per-arch, UEFI firmware, VM config) with where to get
  each part ("Engine setup", docs/BUILD.md), and maps every engine error
  code to an actionable message (-2 config fields, -3 engine launch,
  -4 QMP channel).
- **Snapshot button row overflow** (Save/Restore/List/Delete cut off at the
  screen edge): the row now scrolls horizontally instead of clipping.

## [0.3.1] — 2026-11-30 (Blank-screen crash fix, scan off main thread)

### Fixed
- **Blank screen → auto close (user-reported)**:
  - `Build.SOC_MODEL` is API 31+ — direct access threw `NoSuchFieldError` on
    Android 10/11 devices (hard crash in hardware scan). Now SDK-guarded
  - Crash guard rebuilt: register restart intent (synchronous Binder) then
    kill the process — the app **restarts fresh** with an honest banner
    instead of freezing on a blank screen and being killed by the system
    (the old handler left a dead main looper). Crash-loop guard now
    time-based (15 s healthy runtime resets it)
  - Hardware scan runs on a background dispatcher (no main-thread I/O, no
    ANR) with a loading spinner
- Nested vertical scrolling removed from inner screens (single scroll
  container — smoother, no gesture conflicts)

## [Unreleased] — 0.3.0 (Crash hardening, UI redesign, root website)

### Fixed
- **App-crash hardening (root-cause sweep)**: all engine/UI error handling now
  catches `Throwable` (Errors such as `UnsatisfiedLinkError`/`NoClassDefFoundError`
  were previously uncaught → app died on any engine touch); JNI names+signatures
  audited 1:1 against the Kotlin facade (34/34 verified); screen-level error
  boundary keeps the app alive and shows an honest error card
- **16 KB page-size support** (`ANDROID_SUPPORT_FLEXIBLE_PAGE_SIZES=ON`): the
  native library now dlopens on Android 15/16 devices with 16 KB pages, where
  unaligned libraries fail to load (a likely real-device crash cause)

### Changed
- **UI redesign**: full design system (brand palette, shapes, typography),
  professional dashboard with sectioned feature cards, app header with back
  navigation, desktop viewer no longer embedded in a scroll container
- **New launcher icon** (generated adaptive icon glyph + brand background)
- **Website moved to repository root** (`site/` folder removed), landscape
  hero visual (phone in landscape running Windows 11), favicon added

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
