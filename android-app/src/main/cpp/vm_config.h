#pragma once

// VmConfiguration: validated VM settings + real QEMU argument builder.
// Every argument emitted here matches the engine design in docs/ARCHITECTURE.md.
// Host-side unit tests (tests/native/) verify the generated command lines.

#include <string>
#include <vector>

namespace androwin {

enum class GuestArch { ARM64, X64, X86 };

struct VmConfig {
    std::string vmId;
    std::string name;
    GuestArch arch = GuestArch::ARM64;
    int cpuCores = 2;
    long ramMB = 2048;
    std::string diskPath;      // virtual disk image (raw, sparse)
    long diskBytes = 0;        // virtual disk size (0 => 64 GiB default)
    std::string emulatorPath;  // full path to the qemu-system-* binary (engine package)
    std::string isoPath;       // optional install media
    std::string isoBoot;       // how the media boots: bios | uefi32 | uefi64 ("" unknown)
    std::string firmwarePath;  // QEMU_EFI.fd / OVMF.fd
    std::string qmpSocketPath; // per-VM QMP unix socket (app-private)
    std::string snapshotPath;  // optional incoming migration / saved state
    std::string smbSharePath;  // optional host folder exposed as \\10.0.2.4\qemu
    std::string audioBackend = "none"; // "none" | "wav"
    std::string audioWavPath;  // wav capture path when audioBackend == "wav"
    bool useKvmIfAvailable = true;
    bool kvmAvailable = false; // set by the real /dev/kvm probe
    int displayWidth = 1280;
    int displayHeight = 720;
    int vncDisplay = -1;       // RFB on 127.0.0.1:(5900+N); < 0 clamps to 0 (always served)

    // Parse a VmConfiguration JSON document (schema from VmConfiguration.kt).
    // Throws std::runtime_error on invalid input.
    static VmConfig fromJson(const std::string& jsonText);

    // The QEMU system emulator binary name for this guest architecture.
    std::string emulatorName() const;

    // Full argv (argv[0] = emulator) for this VM. Deterministic and testable.
    std::vector<std::string> buildArgs() const;

    // "kvm" or "tcg" — what this config would actually use right now.
    std::string effectiveBackend() const;
};

} // namespace androwin
