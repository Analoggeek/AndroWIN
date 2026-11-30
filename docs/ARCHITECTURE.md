# AndroWIN — Software Architecture

## 1. High-level flow

```
┌────────────────────────────────────────────────────────────┐
│  Jetpack Compose UI (Kotlin)                               │
│  Dashboard · Hardware scanner · Installer · Desktop viewer │
└───────────────┬────────────────────────────────────────────┘
                │
┌───────────────▼────────────────────────────────────────────┐
│  Kotlin VM Controller                                      │
│  VmConfiguration · VmLifecycle · Snapshots · Recovery      │
└───────────────┬────────────────────────────────────────────┘
                │  JNI (libandrowin.so)
┌───────────────▼────────────────────────────────────────────┐
│  Native engine (C/C++)                                     │
│  qemu_controller · hardware_probe · display/input bridge   │
└───────────────┬────────────────────────────────────────────┘
                │  QMP (QEMU Machine Protocol) + framebuffer
┌───────────────▼────────────────────────────────────────────┐
│  QEMU system emulation                                     │
│  aarch64-softmmu · x86_64-softmmu · i386-softmmu           │
└───────────────┬────────────────────────────────────────────┘
                │
┌───────────────▼────────────────────────────────────────────┐
│  Windows guest (ARM64 / x64 / x86) on UEFI firmware        │
└────────────────────────────────────────────────────────────┘
```

## 2. Two execution engines

### Engine A — ARM64 virtualization (priority)
- Guest: Windows ARM64.
- QEMU `aarch64-softmmu`, `-machine virt,gic-version=3`.
- KVM acceleration **only if** `/dev/kvm` genuinely opens for the app UID.
- **Baseline is TCG** (`-accel tcg,thread=multi`) — acceleration is a bonus, never a promise.

### Engine B — x86/x64 emulation
- Guest: Windows x64 / x86 via QEMU TCG (`x86_64-softmmu`, `i386-softmmu`).
- Higher overhead, lower performance — clearly labelled in the UI.

The app auto-selects the best backend and **never** reports hardware acceleration
while software emulation is running.

## 3. Component map

| Module | Responsibility |
| --- | --- |
| `HardwareScanner` | SoC, CPU cores/features, RAM, GPU (GL/Vulkan), storage, kernel, Android version, KVM probe, thermal & battery state → compatibility report |
| `NativeEngine` (JNI) | Load `libandrowin.so`, start/stop/pause/resume VMs, status & perf telemetry |
| `QemuController` (C++) | Spawn/monitor QEMU per VM, QMP socket per VM, crash detection |
| `VmController` / `VmLifecycle` | VM registry, config persistence, save/restore state |
| `IsoDetector` / `IsoVerifier` | ISO architecture/edition/boot detection, SHA-256 verification |
| `DiskCreator` | QCOW2/RAW creation & safe resize (sparse), free-space checks |
| `FirmwareManager` | UEFI firmware selection per architecture (EDK II) |
| `DisplayBridge` / `InputBridge` | Framebuffer rendering, touch→pointer, keyboard (InputConnection), on-screen keyboard |
| `PerformanceMonitor` | vCPU/RAM/disk I/O/network/FPS/temperature dashboards, perf profiles |
| `StorageManager` | App-private VM storage, SAF import/export, backup/restore, low-storage warnings |
| `DownloadManager` | Engine package downloads with signed manifest + SHA-256 verification |
| `VmForegroundService` | Keeps VM alive under Android background rules (foreground service + notification) |

## 4. Storage model

- VM disks and firmware live in **app-private storage** by default.
- ISO import / disk export goes through the **Storage Access Framework** only —
  no blanket storage permission, never touching or repartitioning physical storage.
- Engine components are downloaded at first launch (stage-2 package) instead of
  shipping a multi-GB APK; every component is hash-verified against
  `engine-manifest/manifest.template.json`.

## 5. VM management protocol

- One **QMP** unix socket per VM, in app-private storage (not `/data/local/tmp`).
- Lifecycle commands: `system_powerdown`, `stop`, `cont`, `savevm`/`loadvm` (where supported).
- All QEMU processes run as the app UID inside the app sandbox — no root.

## 6. Resource safety

- Default allocations never take all RAM/cores — Android keeps a reserved budget.
- Profiles: **Battery saver · Balanced · Maximum performance** + thermal protection,
  memory-pressure detection, automatic VM suspension.
- Starting recommendations (calibrated live at runtime):

| Device RAM | VM RAM start |
| --- | --- |
| 4 GB | 1 GB |
| 6 GB | 1.5 GB |
| 8 GB | 2 GB |
| 12 GB | 3–4 GB |
| 16 GB | 4–6 GB |
| 24 GB | 6–8 GB |

Disk presets (QCOW2 sparse, not pre-allocated): 64 / 128 / 256 / 512 GB.
