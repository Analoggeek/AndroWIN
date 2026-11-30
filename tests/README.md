# AndroWIN — Test Matrix

The project is **not** release-ready until this matrix passes on physical
devices. Emulator results do not count for virtualization tests.

## Native unit tests (run on any Linux host, no Android SDK)

`tests/native/run_tests.sh` builds and runs two suites against the exact code
that ships in the APK, and is executed by CI on every push:

- `test_engine` (77 checks): JSON parser, VmConfig validation + per-arch QEMU
  argv matrices (incl. loopback VNC endpoint), QMP client vs a forked fake
  QEMU server (event queuing, coalesced-read buffering), ISO inspector vs
  synthetic ISO 9660/El Torito images (`make_test_iso.py`)
- `test_modules` (64 checks): SHA-256 vs FIPS 180-4 vectors + Python hashlib
  cross-check, engine manifest verifier (generate/verify/tamper/missing),
  input bridge (touch→QMP pointer, Android keycode→QEMU QKeyCode), perf
  sampler (/proc + thermal schema and sanity)
- `test_display` (37 checks): RFB/VNC client vs `fake_vnc_server.py` over real
  TCP — handshake, pixel-perfect raw frames, CopyRect, DesktopSize resize,
  input messages, clean failure paths

## Device matrix

| Class | Devices | Focus |
| --- | --- | --- |
| Primary | Snapdragon flagship (e.g. 8-series) | KVM detection, ARM64 perf, thermals |
| Secondary | MediaTek Dimensity | Compatibility, CPU emulation, thermals |
| Secondary | Samsung Exynos | Graphics compatibility, memory management |
| Secondary | Google Tensor | Engine compatibility, Android-version spread |
| Low-end | 4–6 GB RAM devices | Graceful degradation, safe limits |
| Tablets | large screens | Desktop mode, external display |

Android versions: 10 → current. RAM classes: 4 / 6 / 8 / 12 / 16 GB.

## Functional tests

| Test | Acceptance criteria |
| --- | --- |
| APK installation | Installs and runs **without root** |
| Engine download | Signature + SHA-256 verified; tampered package rejected |
| Hardware scanner | Accurate report; KVM true only when `/dev/kvm` really opens |
| ARM64 VM | UEFI firmware + Windows ARM64 installer boots |
| x64 VM | UEFI + Windows x64 installer boots (TCG, slow is OK, fake is not) |
| x86 VM | Legacy installer boots |
| ISO import | SAF import, SHA-256 computed, integrity verified |
| Virtual disk | QCOW2 create/mount/persist across app restarts |
| Touch input | Pointer works in Windows Setup and desktop |
| Keyboard/mouse | Physical + on-screen keyboard work |
| Audio | Guest audio audible, no host crash |
| Networking | Guest internet via NAT; respects VPN state |
| Shutdown | Clean powerdown, no corrupted disk |
| Recovery | VM restarts after kill/crash; snapshots restore |
| Thermal | Sustained load throttles safely, no device reboot |
| Memory | Low-memory triggers suspension, Android stays alive |
| Background | VM survives via foreground service; killed only by user/OOM policy |

## Non-functional

- Performance benchmarks per device class recorded in the compatibility report.
- 24h soak test on the primary device: no leak, no thermal runaway.
- Every UI button must perform its intended function (no dead controls).
