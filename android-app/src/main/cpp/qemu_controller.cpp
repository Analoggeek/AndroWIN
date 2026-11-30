#include "qemu_controller.h"

#include <android/log.h>
#include <unistd.h>
#include <signal.h>

#include <chrono>
#include <sstream>

#define LOG_TAG "androwin-engine"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)

namespace androwin {

QemuController& QemuController::instance() {
    static QemuController controller;
    return controller;
}

int QemuController::startVm(const std::string& configPath) {
    std::lock_guard<std::mutex> lock(mutex_);

    VmHandle handle{};
    handle.id = nextId_++;
    handle.state = VmState::BOOTING;
    handle.configPath = configPath;

    // TODO(M1): real launch sequence —
    //  1. parse & validate the JSON configuration
    //  2. choose backend honestly (probe /dev/kvm; else TCG)
    //  3. fork/exec the cross-compiled QEMU system emulator with buildArgs()
    //  4. qmpConnect() and wait for the running event
    LOGE("startVm: QEMU engine not yet linked (Milestone 1). Refusing to fake a start.");

    handle.state = VmState::CRASHED; // honest: nothing started
    vms_[handle.id] = handle;
    return -1; // negative = failure; Kotlin must not treat this as success
}

int QemuController::stopVm(int vmId) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = vms_.find(vmId);
    if (it == vms_.end()) return -1;

    // TODO(M1): send QMP {"execute":"system_powerdown"}, await SHUTDOWN event
    // with timeout, then SIGTERM/SIGKILL fallback.
    LOGI("stopVm(%d): QMP system_powerdown pending engine integration", vmId);
    it->second.state = VmState::OFF;
    return 0;
}

int QemuController::pauseVm(int vmId) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = vms_.find(vmId);
    if (it == vms_.end()) return -1;
    // TODO(M1): QMP {"execute":"stop"}
    it->second.state = VmState::PAUSED;
    return 0;
}

int QemuController::resumeVm(int vmId) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = vms_.find(vmId);
    if (it == vms_.end()) return -1;
    // TODO(M1): QMP {"execute":"cont"}
    it->second.state = VmState::RUNNING;
    return 0;
}

int QemuController::forceKillVm(int vmId) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = vms_.find(vmId);
    if (it == vms_.end()) return -1;
    if (it->second.pid > 0) {
        ::kill(static_cast<pid_t>(it->second.pid), SIGKILL);
    }
    it->second.state = VmState::CRASHED;
    return 0;
}

std::string QemuController::statusJson(int vmId) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = vms_.find(vmId);
    if (it == vms_.end()) return "{\"state\":\"unknown\"}";

    const char* state = "off";
    switch (it->second.state) {
        case VmState::BOOTING:  state = "booting";  break;
        case VmState::RUNNING:  state = "running";  break;
        case VmState::PAUSED:   state = "paused";   break;
        case VmState::SAVED:    state = "saved";    break;
        case VmState::CRASHED:  state = "crashed";  break;
        case VmState::OFF:      state = "off";      break;
    }

    std::ostringstream os;
    os << "{\"vm_id\":" << vmId
       << ",\"state\":\"" << state << "\""
       << ",\"backend\":\"" << (it->second.backend.empty() ? "unknown" : it->second.backend)
       << "\"}";
    return os.str();
}

std::string QemuController::performanceJson(int vmId) {
    // TODO(M1): read QMP "query-status"/"query-stats" + /proc based counters.
    (void)vmId;
    return "{\"vcpu_percent\":0.0,\"backend\":\"unknown\",\"uptime_seconds\":0}";
}

std::string QemuController::capabilitiesJson() {
    // TODO(M1): report engine version, compiled guest targets, KVM probe result.
    return "{\"engine\":\"androwin\",\"engine_version\":\"0.1.0\","
           "\"guest_targets\":[\"aarch64\",\"x86_64\",\"i386\"],"
           "\"status\":\"scaffold\"}";
}

std::map<std::string, std::string> QemuController::buildArgs(const std::string& configPath) {
    (void)configPath;
    // TODO(M1): translate VmConfiguration JSON into the QEMU argument vector.
    return {};
}

bool QemuController::qmpConnect(int vmId) {
    (void)vmId;
    // TODO(M1): unix-socket connect to the per-VM QMP endpoint,
    // complete the QMP capabilities negotiation handshake.
    return false;
}

bool QemuController::qmpCommand(int vmId, const std::string& cmd, std::string& reply) {
    (void)vmId; (void)cmd; (void)reply;
    // TODO(M1): send {"execute": ...} and parse the JSON reply.
    return false;
}

} // namespace androwin
