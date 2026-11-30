# AndroWIN — Release Guide & v1.0 Checklist

## Release artifacts

| Artifact | Produced by | Notes |
| --- | --- | --- |
| `androwin-<version>.apk` | `scripts/package-apk.sh` | Signed release APK (`arm64-v8a`) |
| `androwin-<version>.aab` | `scripts/package-apk.sh` | Play Store bundle |
| `engine-<version>-arm64-v8a.tar.zst` | `scripts/package-apk.sh` | Stage-2 package: QEMU + firmware + drivers |
| `manifest.json` | `scripts/verify-dependencies.sh --write-manifest` | SHA-256 of every component (signed at release) |
| Source tarball | git archive of the release tag | **Required by QEMU's GPL-2.0** |

## Packaging flow (build host)

```bash
# 1. Build + stage the engine
./scripts/build-qemu.sh          # QEMU for Android arm64-v8a (all 3 guest targets)
./scripts/build-firmware.sh      # EDK II: QEMU_EFI.fd + OVMF.fd

# 2. Verify every component hash
./scripts/verify-dependencies.sh

# 3. Native test suites must pass before anything is packaged
./tests/native/run_tests.sh      # expect: 0 failures across all suites

# 4. Signed release
export ANDROWIN_KEYSTORE=/secure/androwin-release.jks   # protected env only
export ANDROWIN_KEYSTORE_PASSWORD=...
./scripts/package-apk.sh
```

## Signing rules

- Keystore lives in protected CI secrets — **never** in git (`.gitignore` blocks `*.jks`).
- The engine manifest is signed at release; the app rejects packages whose
  SHA-256s don't match (`ManifestVerifier`).
- Version pinning: NDK, QEMU tag, EDK II tag, Gradle plugin versions are fixed
  in the scripts; a release built twice from the same tag produces the same
  component hashes.

## v1.0 release checklist

### Gate 1 — physical device validation (the real Milestone-1/2 exit)
- [ ] `build-qemu.sh` produces working `qemu-system-*` binaries on the pinned NDK
- [ ] APK installs on a physical ARM64 phone **without root**
- [ ] Stage-2 engine download + SHA-256 verification succeeds on-device
- [ ] A tiny ARM64 Linux test VM boots (framebuffer visible in desktop viewer)
- [ ] Windows ARM64 Setup boots from imported ISO, accepts touch/keyboard
- [ ] Full Windows install completes; desktop is usable (browser/office)
- [ ] Clean ACPI shutdown leaves an uncorrupted qcow2; restart works
- [ ] Snapshot save/restore works on-device
- [ ] SMB share visible in Windows as `\\10.0.2.4\qemu`
- [ ] Audio playback audible (wav capture path at minimum)
- [ ] 24h soak test: no leak, no thermal runaway, no process kill while VM runs

### Gate 2 — compatibility & honesty
- [ ] Compatibility report per device class (Snapdragon/MediaTek/Exynos/Tensor)
- [ ] UI never claims KVM unless the probe succeeds on that device
- [ ] Every screen's buttons verified functional (no dead controls)
- [ ] docs/LIMITATIONS.md matches observed behavior

### Gate 3 — legal & distribution
- [ ] GPL-2.0 text shipped; QEMU source + our patches published
- [ ] All third-party notices in `LICENSES/THIRD_PARTY.md` completed
- [ ] No Windows ISO / license-key material in any artifact
- [ ] Engine manifest signed; release notes state system requirements honestly

### Gate 4 — engineering hygiene
- [ ] CI green on the release tag (native suites + shellcheck)
- [ ] CHANGELOG.md updated
- [ ] Debug symbols archived; crash reporting enabled
- [ ] `versionCode`/`versionName` bumped; release tagged `v1.0.0`

## Post-release

- Publish engine package + manifest to the release server (HTTPS).
- Keep the previous engine package available for one-click rollback.
- Track device compatibility reports as issues with the `compatibility` label.
