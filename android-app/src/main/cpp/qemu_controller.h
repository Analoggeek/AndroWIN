#pragma once

#include <string>
#include <map>
#include <mutex>

namespace androwin {

enum class VmState { OFF, BOOTING, RUNNING, PAUSED, SAVED, CRASHED };

struct VmHandle {
    int id;
    VmState state;
    std::string configPath;
    std::string qmpSocketPath;
    long pid;            // QEMU process id once spawned
    std::string backend; // "kvm" or "tcg" — reported honestly
};

/**
 * QEMU lifecycle controller.
 *
 * Owns one QEMU process per VM plus its private QMP (QEMU Machine Protocol)
 * unix socket in app-private storage. Communicates with the Kotlin layer via
 * the JNI bridge in jni_bridge.cpp.
 *
 * Implementation status: process/QMP plumbing is scaffolded; the actual QEMU
 * embedding (exec of the cross-compiled qemu-system-* with the validated
 * argument set) lands in Milestone 1 — see docs/ROADMAP.md. No function here
 * pretends a VM started when it did not.
 */
class QemuController {
public:
    static QemuController& instance();

    int startVm(const std::string& configPath);
    int stopVm(int vmId);
    int pauseVm(int vmId);
    int resumeVm(int vmId);
    int forceKillVm(int vmId);

    std::string statusJson(int vmId);
    std::string performanceJson(int vmId);
    std::string capabilitiesJson();

private:
    QemuController() = default;

    // Build the QEMU argv for a validated configuration (per-architecture).
    // TODO(M1): parse config JSON and emit the real command line, e.g.
    //   ARM64: qemu-system-aarch64 -machine virt,gic-version=3 -cpu max
    //          -accel tcg,thread=multi|-accel kvm -smp N -m M
    //          -bios QEMU_EFI.fd -drive file=*.qcow2,format=qcow2,if=none,id=disk0
    //          -device virtio-blk-pci,drive=disk0 -nic user,model=virtio-net-pci
    //          -display none -qmp unix:<private>/vm-N.qmp,server=on,wait=off
    std::map<std::string, std::string> buildArgs(const std::string& configPath);

    // QMP helpers
    bool qmpConnect(int vmId);
    bool qmpCommand(int vmId, const std::string& cmd, std::string& reply);

    std::mutex mutex_;
    std::map<int, VmHandle> vms_;
    int nextId_ = 0;
};

} // namespace androwin
