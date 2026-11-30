#pragma once

#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include "qmp_client.h"
#include "vm_config.h"

namespace androwin {

enum class VmState { OFF, BOOTING, RUNNING, PAUSED, SAVED, CRASHED };

struct VmHandle {
    int id = -1;
    VmState state = VmState::OFF;
    VmConfig config;
    long pid = -1;
    std::string backend; // "kvm" or "tcg" — reported honestly
    long startedAtMs = 0;
};

/**
 * QEMU lifecycle controller.
 *
 * Owns one QEMU process per VM plus its private QMP unix socket in app-private
 * storage. Real implementation: parses the validated VmConfiguration JSON,
 * spawns the architecture-matched QEMU system emulator, negotiates QMP, and
 * translates lifecycle commands (powerdown/stop/cont) over the protocol.
 * Nothing here fakes a running VM: if spawn or QMP negotiation fails, startVm
 * returns a negative code and the VM stays in CRASHED/OFF state.
 */
class QemuController {
public:
    static QemuController& instance();

    // Returns the VM id (>= 0) on success, negative error code on failure:
    //   -1 generic, -2 bad config, -3 spawn failed, -4 QMP negotiation failed
    int startVm(const std::string& configPath);
    int stopVm(int vmId);       // graceful ACPI powerdown with timeout -> SIGTERM -> SIGKILL
    int pauseVm(int vmId);      // QMP stop
    int resumeVm(int vmId);     // QMP cont
    int forceKillVm(int vmId);  // SIGKILL, last resort

    std::string statusJson(int vmId);
    std::string performanceJson(int vmId);
    std::string capabilitiesJson();

private:
    QemuController() = default;

    bool spawn(const VmHandle& handle, long& pidOut);
    static long nowMs();
    static bool fileExists(const std::string& path);

    std::mutex mutex_;
    std::map<int, VmHandle> vms_;
    std::map<int, std::unique_ptr<QmpClient>> qmp_;
    int nextId_ = 0;
};

} // namespace androwin
