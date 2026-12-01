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
    //   -1 generic, -2 bad config, -3 spawn failed (exec refused/missing),
    //   -4 QMP negotiation failed, -5 disk creation failed,
    //   -6 engine exited before it opened its control socket
    int startVm(const std::string& configPath);
    int stopVm(int vmId);       // graceful ACPI powerdown with timeout -> SIGTERM -> SIGKILL
    int pauseVm(int vmId);      // QMP stop
    int resumeVm(int vmId);      // QMP cont

    // --- Resource governance (85% budget; docs/ARCHITECTURE.md) ---
    // Balloon the guest toward [megabytes] resident RAM (QMP "balloon").
    int vmSetBalloon(int vmId, long megabytes);
    // Throttle vCPU wall time by [percent]: 0 = full speed, 99 = heavy.
    int vmSetCpuThrottle(int vmId, int percent);
    int vmGetCpuThrottle(int vmId);
    int forceKillVm(int vmId);  // SIGKILL, last resort

    std::string statusJson(int vmId);
    // Tail of the most recent engine (QEMU) log — for actionable error paths.
    std::string engineLogTail();
    std::string performanceJson(int vmId);
    std::string capabilitiesJson();

    // Input injection via QMP input-send-event (built by InputBridge).
    // Returns 0 on success, negative on failure (unmapped key returns 0 with
    // no event sent — nothing is ever faked into the guest).
    int sendTouch(int vmId, float x, float y, int viewW, int viewH, bool down, bool isMove);
    int sendKey(int vmId, int androidKeycode, bool down);

    // Snapshots (via SnapshotManager over QMP). 0 = success, negative = error.
    int saveSnapshot(int vmId, const std::string& tag, const std::string& stateFile,
                     std::string& err);
    int loadSnapshot(int vmId, const std::string& tag, const std::string& stateFile,
                     std::string& err);
    int deleteSnapshot(int vmId, const std::string& tag, std::string& err);
    std::string listSnapshotsJson(int vmId);

private:
    QemuController() = default;

    bool spawn(const VmHandle& handle, long& pidOut);
    static long nowMs();
    static bool fileExists(const std::string& path);

    std::mutex mutex_;
    std::map<int, VmHandle> vms_;
    std::string lastEngineLogPath_;
    std::map<int, std::unique_ptr<QmpClient>> qmp_;
    int nextId_ = 0;
    std::map<int, int> throttlePct_;
};

} // namespace androwin
