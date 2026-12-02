#include "vm_config.h"

#include <stdexcept>

#include "json.h"

namespace androwin {

namespace {

GuestArch parseArch(const std::string& raw) {
    if (raw == "arm64" || raw == "aarch64") return GuestArch::ARM64;
    if (raw == "x64" || raw == "x86_64" || raw == "amd64") return GuestArch::X64;
    if (raw == "x86" || raw == "i386") return GuestArch::X86;
    throw std::runtime_error("VmConfig: unknown architecture '" + raw + "'");
}

} // namespace

VmConfig VmConfig::fromJson(const std::string& jsonText) {
    auto root = json::Value::parse(jsonText);
    if (!root.isObject()) throw std::runtime_error("VmConfig: root must be an object");

    VmConfig cfg;
    cfg.vmId = root["vm_id"].asString();
    cfg.name = root["name"].asString();
    cfg.arch = parseArch(root["architecture"].asString());
    cfg.cpuCores = static_cast<int>(root["cpu_cores"].asLong(2));
    cfg.ramMB = root["ram_bytes"].asLong(0) / (1024 * 1024);
    if (root["ram_mb"].isNumber()) cfg.ramMB = root["ram_mb"].asLong();
    cfg.diskPath = root["disk_path"].asString();
    if (root["disk_bytes"].isNumber()) cfg.diskBytes = root["disk_bytes"].asLong();
    cfg.emulatorPath = root["emulator_path"].asString();
    cfg.isoPath = root["iso_path"].isNull() ? "" : root["iso_path"].asString();
    // How the install media boots: "bios", "uefi32" or "uefi64" ("" = unknown).
    cfg.isoBoot = root["iso_boot"].asString();
    cfg.firmwarePath = root["firmware_path"].asString();
    cfg.qmpSocketPath = root["qmp_socket_path"].asString();
    cfg.snapshotPath = root["snapshot_path"].asString();
    cfg.smbSharePath = root["smb_share_path"].asString();
    cfg.audioBackend = root["audio_backend"].asString();
    if (cfg.audioBackend.empty()) cfg.audioBackend = "none";
    cfg.audioWavPath = root["audio_wav_path"].asString();
    cfg.useKvmIfAvailable = root["backend"].asString() != "tcg";
    cfg.kvmAvailable = root["kvm_available"].asBool(false);
    if (root["display_width"].isNumber())
        cfg.displayWidth = static_cast<int>(root["display_width"].asLong());
    if (root["display_height"].isNumber())
        cfg.displayHeight = static_cast<int>(root["display_height"].asLong());
    if (root["vnc_display"].isNumber())
        cfg.vncDisplay = static_cast<int>(root["vnc_display"].asLong());

    // Validation — fail early and loudly, never start a mis-configured VM.
    if (cfg.vmId.empty()) throw std::runtime_error("VmConfig: vm_id required");
    if (cfg.diskPath.empty()) throw std::runtime_error("VmConfig: disk_path required");
    if (cfg.firmwarePath.empty()) throw std::runtime_error("VmConfig: firmware_path required");
    if (cfg.qmpSocketPath.empty()) throw std::runtime_error("VmConfig: qmp_socket_path required");
    if (cfg.cpuCores < 1 || cfg.cpuCores > 8)
        throw std::runtime_error("VmConfig: cpu_cores out of safe range [1..8]");
    if (cfg.ramMB < 512)
        throw std::runtime_error("VmConfig: ram below minimum (512 MB)");
    return cfg;
}

std::string VmConfig::emulatorName() const {
    switch (arch) {
        case GuestArch::ARM64: return "qemu-system-aarch64";
        case GuestArch::X64:   return "qemu-system-x86_64";
        case GuestArch::X86:   return "qemu-system-i386";
    }
    return "qemu-system-aarch64";
}

std::string VmConfig::effectiveBackend() const {
    return (useKvmIfAvailable && kvmAvailable) ? "kvm" : "tcg";
}

std::vector<std::string> VmConfig::buildArgs() const {
    std::vector<std::string> args;
    args.push_back(emulatorName());

    // QEMU's data files (option ROMs, VNC keymaps, SeaBIOS) ship in the engine
    // package beside the binaries (components/pc-bios). Point the BIOS /
    // option-ROM search path there — without them QEMU aborts before its control
    // socket ever comes up ("failed to find romfile").
    std::string biosDir;
    if (!emulatorPath.empty()) {
        const std::string::size_type slash = emulatorPath.find_last_of('/');
        biosDir =
            (slash == std::string::npos ? std::string(".") : emulatorPath.substr(0, slash))
            + "/pc-bios";
        args.push_back("-L");
        args.push_back(biosDir);
    }

    // --- Machine + CPU -------------------------------------------------
    switch (arch) {
        case GuestArch::ARM64:
            args.push_back("-machine"); args.push_back("virt,gic-version=3");
            args.push_back("-cpu"); args.push_back(useKvmIfAvailable && kvmAvailable ? "host" : "max");
            break;
        case GuestArch::X64:
            // i440FX ("pc") — the machine the reference Android QEMU app
            // (Limbo) boots ISOs with. Q35 has no IDE controller (SATA/AHCI
            // only) and SeaBIOS CD boot through the AHCI path is exactly
            // where "No bootable device" showed up.
            args.push_back("-machine"); args.push_back("pc");
            args.push_back("-cpu"); args.push_back(useKvmIfAvailable && kvmAvailable ? "host" : "max");
            break;
        case GuestArch::X86:
            args.push_back("-machine"); args.push_back("pc");
            // 32-bit guest target: qemu32 — a 64-bit model makes TCG spam
            // "doesn't support requested feature: .lm" warnings on i386.
            args.push_back("-cpu"); args.push_back("qemu32");
            break;
    }

    // --- Acceleration (honest) ----------------------------------------
    if (useKvmIfAvailable && kvmAvailable) {
        args.push_back("-accel"); args.push_back("kvm");
    } else {
        args.push_back("-accel"); args.push_back("tcg,thread=multi");
    }

    // --- Memory + CPU topology ----------------------------------------
    args.push_back("-smp"); args.push_back(std::to_string(cpuCores));
    args.push_back("-m"); args.push_back(std::to_string(ramMB));
    // Balloon device: the ResourceGovernor reclaims guest RAM through the
    // QMP "balloon" command when the host approaches its memory budget.
    args.push_back("-device"); args.push_back("virtio-balloon-pci,id=balloon0");

    // --- Firmware ---------------------------------------------------------
    // Match the firmware to the install media: BIOS media needs SeaBIOS,
    // UEFI media needs UEFI firmware of the right width. OVMF (64-bit) cannot
    // execute on qemu-system-i386 (no long mode), and UEFI-only 32-bit media
    // needs the 32-bit OVMF build — the guest otherwise never initializes its
    // display ("No bootable device" / "Guest has not initialized the display").
    const std::string::size_type fwSlash = firmwarePath.find_last_of('/');
    const std::string firmwareDir =
        (fwSlash == std::string::npos) ? std::string(".") : firmwarePath.substr(0, fwSlash);
    std::string fw = firmwarePath;
    if (arch == GuestArch::X86) {
        if (isoBoot == "uefi32") {
            fw = firmwareDir + "/OVMF32.fd";
        } else {
            fw = biosDir.empty() ? firmwarePath : biosDir + "/bios.bin";
        }
    } else if (arch == GuestArch::X64) {
        if (isoBoot == "bios") {
            // BIOS-only install media cannot boot under OVMF (no CSM) — SeaBIOS.
            fw = biosDir.empty() ? firmwarePath : biosDir + "/bios.bin";
        } else if (isoBoot == "uefi32") {
            // 32-bit-only UEFI media: OVMF X64 cannot run BOOTIA32.EFI.
            fw = firmwareDir + "/OVMF32.fd";
        }
    }
    args.push_back("-bios");
    args.push_back(fw);

    // --- Storage: disk + optional install media ------------------------
    // Raw sparse image (thin-provisioned on any modern filesystem) — created
    // by the app before boot, so no qemu-img dependency on-device.
    if (arch == GuestArch::ARM64) {
        // virt machine: virtio storage only.
        args.push_back("-drive");
        args.push_back("file=" + diskPath + ",format=raw,if=none,id=disk0");
        args.push_back("-device");
        args.push_back("virtio-blk-pci,drive=disk0,id=virtiodisk0");
        if (!isoPath.empty()) {
            args.push_back("-cdrom");
            args.push_back(isoPath);
        }
    } else {
        // x86/x64 on i440FX: the Limbo-proven IDE formula. Windows setup
        // sees IDE disks with zero extra drivers, and SeaBIOS boots IDE/
        // ATAPI media through the most-tested path in existence.
        args.push_back("-drive");
        args.push_back("index=0,if=ide,media=disk,format=raw,file=" + diskPath);
        if (!isoPath.empty()) {
            // CD on the secondary IDE bus (ide1-cd0), like Limbo.
            args.push_back("-drive");
            args.push_back("index=2,if=ide,media=cdrom,format=raw,file=" + isoPath);
        }
    }
    if (!isoPath.empty()) {
        // Boot install media first — a fresh disk has no loader, and the
        // default order tries the hard disk before the CD.
        args.push_back("-boot");
        args.push_back("order=d");
    }

    // --- Graphics / input ---------------------------------------------
    if (arch == GuestArch::ARM64) {
        args.push_back("-device"); args.push_back("virtio-gpu-pci");
        args.push_back("-device"); args.push_back("virtio-keyboard-pci");
        args.push_back("-device"); args.push_back("virtio-mouse-pci");
    } else {
        // Standard VGA (Bochs VBE) — the display path OVMF lights up at
        // firmware init. With virtio-vga the firmware can leave the scanout
        // unconnected, and QEMU then shows its own "Display output is not
        // active" placeholder instead of the guest screen.
        args.push_back("-device"); args.push_back("VGA");
        args.push_back("-device"); args.push_back("qemu-xhci");
        args.push_back("-device"); args.push_back("usb-tablet");
    }

    // --- Network: user-mode NAT (+ optional SMB share) -----------------
    // With smb= the guest reaches the host folder at \\10.0.2.4\qemu —
    // the driver-free Windows file-transfer path (no 9p driver needed).
    if (!smbSharePath.empty()) {
        args.push_back("-netdev");
        args.push_back("user,id=net0,smb=" + smbSharePath);
        args.push_back("-device");
        args.push_back(arch == GuestArch::ARM64 ? "virtio-net-pci,netdev=net0"
                                                : "e1000e,netdev=net0");
    } else {
        args.push_back("-nic");
        args.push_back(arch == GuestArch::ARM64 ? "user,model=virtio-net-pci"
                                                : "user,model=e1000e");
    }

    // --- Audio ---------------------------------------------------------
    // "none" by default; "wav:<path>" gives a verifiable capture path until
    // the Android AudioTrack backend lands (docs/ROADMAP.md M4).
    if (audioBackend == "wav" && !audioWavPath.empty()) {
        args.push_back("-audiodev");
        args.push_back("wav,id=aud0,path=" + audioWavPath);
    } else {
        args.push_back("-audiodev");
        args.push_back("none,id=aud0");
    }
    if (arch == GuestArch::ARM64) {
        args.push_back("-device");
        args.push_back("virtio-sound-pci,audiodev=aud0");
    } else {
        args.push_back("-device");
        args.push_back("intel-hda");
        args.push_back("-device");
        args.push_back("hda-duplex,audiodev=aud0");
    }

    // --- Display: none (rendered by the native display bridge) --------
    args.push_back("-display"); args.push_back("none");

    // --- RFB endpoint for the in-app display bridge -------------------
    // Loopback only: the Android app connects to its own QEMU on-device.
    // ALWAYS served — the app's only display path is this endpoint
    // (-display none). A config without a usable vnc_display must still
    // get one (display 0): a silently skipped -vnc means a black viewer
    // while the VM actually runs.
    args.push_back("-vnc");
    args.push_back("127.0.0.1:" + std::to_string(vncDisplay < 0 ? 0 : vncDisplay));

    // --- Control: per-VM QMP socket in app-private storage ------------
    args.push_back("-qmp");
    args.push_back("unix:" + qmpSocketPath + ",server=on,wait=off");

    // --- Saved-state restore (optional) -------------------------------
    if (!snapshotPath.empty()) {
        args.push_back("-incoming");
        args.push_back("exec:cat " + snapshotPath);
    }

    return args;
}

} // namespace androwin
