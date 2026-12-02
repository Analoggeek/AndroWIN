#include "qemu_controller.h"

#ifdef __ANDROID__
#include <android/log.h>
#define LOG_TAG "androwin-engine"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)
#else
// Host-side unit tests: log to stdio instead of the Android log daemon.
#include <cstdio>
#define LOGI(...) do { printf(__VA_ARGS__); printf("\n"); } while (0)
#define LOGE(...) do { fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } while (0)
#endif

#include <fcntl.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <sstream>
#include <stdexcept>

#include "json.h"
#include "input_bridge.h"
#include "vm_snapshot.h"

namespace androwin {

QemuController& QemuController::instance() {
    static QemuController controller;
    return controller;
}

long QemuController::nowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

bool QemuController::fileExists(const std::string& path) {
    struct stat st{};
    return ::stat(path.c_str(), &st) == 0;
}

bool QemuController::spawn(const VmHandle& handle, long& pidOut) {
    auto args = handle.config.buildArgs();

    std::vector<char*> argv;
    argv.reserve(args.size() + 1);
    for (const auto& a : args) {
        argv.push_back(const_cast<char*>(a.c_str()));
    }
    argv.push_back(nullptr);

    // Resolve the emulator binary. Preferred source is the config's explicit
    // emulator_path (written by the app from the verified engine package), with
    // fallbacks to ANDROWIN_QEMU_DIR and finally PATH (host-side tests).
    std::string emulator = args[0];
    if (!handle.config.emulatorPath.empty()) {
        emulator = handle.config.emulatorPath;
        if (!fileExists(emulator)) {
            LOGE("spawn: emulator_path not found: %s", emulator.c_str());
            return false;
        }
        // Tar extraction can drop the exec bit — restore it for our own binary.
        ::chmod(emulator.c_str(), 0755);
    } else {
        const char* engineDir = ::getenv("ANDROWIN_QEMU_DIR");
        if (engineDir && *engineDir) {
            emulator = std::string(engineDir) + "/" + args[0];
            if (!fileExists(emulator)) {
                LOGE("spawn: emulator not found at %s", emulator.c_str());
                return false;
            }
            ::chmod(emulator.c_str(), 0755);
        }
    }

    argv[0] = const_cast<char*>(emulator.c_str());

    // Engine stderr goes to a per-VM log file — "why did QEMU exit?" must be
    // answerable from the device without adb.
    std::string logPath = handle.config.qmpSocketPath + ".log";

    // exec-failure reporting: the write end carries FD_CLOEXEC, so a successful
    // execvp closes it silently. A failure writes errno to the parent — this
    // distinguishes "binary would not start" from "started but no QMP".
    int execErr[2];
    if (::pipe(execErr) != 0) return false;
    ::fcntl(execErr[1], F_SETFD, FD_CLOEXEC);

    pid_t pid = ::fork();
    if (pid < 0) {
        ::close(execErr[0]);
        ::close(execErr[1]);
        return false;
    }
    if (pid == 0) {
        // Child: detach from the app's stdio, exec QEMU. Capture BOTH stdout
        // and stderr: some Android/QEMU builds emit fatal loader and startup
        // diagnostics on stdout. Truncate per attempt so an old failure cannot
        // be mistaken for the current VM's log.
        ::setsid();
        int devnull = ::open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            ::dup2(devnull, STDIN_FILENO);
            ::close(devnull);
        }
        int logfd = ::open(logPath.c_str(),
                           O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
        if (logfd >= 0) {
            ::dup2(logfd, STDOUT_FILENO);
            ::dup2(logfd, STDERR_FILENO);
            ::close(logfd);
        } else {
            // Preserve a visible diagnostic if app-private log storage cannot
            // be opened; do not silently discard QEMU's stderr.
            LOGE("spawn: cannot open QEMU log %s: %s",
                 logPath.c_str(), ::strerror(errno));
        }
        ::close(execErr[0]);
        ::execvp(emulator.c_str(), argv.data());
        int err = errno;
        (void)!::write(execErr[1], &err, sizeof err);
        ::_exit(127); // exec failed
    }

    ::close(execErr[1]);
    int execErrno = 0;
    ssize_t n = ::read(execErr[0], &execErrno, sizeof execErrno);
    ::close(execErr[0]);
    if (n == static_cast<ssize_t>(sizeof execErrno)) {
        LOGE("spawn: execvp(%s) failed: %s", emulator.c_str(), ::strerror(execErrno));
        ::waitpid(pid, nullptr, 0);
        return false;
    }

    lastEngineLogPath_ = logPath;
    pidOut = pid;
    return true;
}

// A previous engine can outlive the app process (Android stops the app but the
// forked QEMU keeps running), leaving the disk write-locked so every new start
// fails with "Failed to get write lock". Before spawning, terminate whatever
// engine this VM's pid file still points at — the target is verified through
// its /proc cmdline so a recycled PID can never be hit.
static void killStaleEngine(const std::string& qmpSocketPath) {
    const std::string pidFile = qmpSocketPath + ".pid";
    FILE* f = ::fopen(pidFile.c_str(), "r");
    if (!f) return;
    long pid = 0;
    if (::fscanf(f, "%ld", &pid) != 1) pid = 0;
    ::fclose(f);
    ::unlink(pidFile.c_str());
    if (pid <= 1) return;

    char procPath[64];
    std::snprintf(procPath, sizeof procPath, "/proc/%ld/cmdline", pid);
    int fd = ::open(procPath, O_RDONLY);
    if (fd < 0) return; // already gone
    char buf[8192];
    ssize_t n = ::read(fd, buf, sizeof buf - 1);
    ::close(fd);
    if (n <= 0) return;
    if (std::string(buf, static_cast<size_t>(n)).find(qmpSocketPath) == std::string::npos) {
        return; // recycled PID — never kill a stranger
    }
    LOGI("startVm: terminating stale engine pid %ld (holds this VM's disk)", pid);
    ::kill(static_cast<pid_t>(pid), SIGTERM);
    for (int i = 0; i < 20; ++i) {
        if (::kill(static_cast<pid_t>(pid), 0) != 0) break;
        ::usleep(100 * 1000);
        if (i == 19) ::kill(static_cast<pid_t>(pid), SIGKILL);
    }
}

int QemuController::startVm(const std::string& configPath) {
    std::lock_guard<std::mutex> lock(mutex_);

    VmHandle handle;
    try {
        std::string text;
        {
            // Read the configuration file produced by VmConfigStore (Kotlin).
            FILE* f = ::fopen(configPath.c_str(), "rb");
            if (!f) {
                LOGE("startVm: cannot open config %s", configPath.c_str());
                return -2;
            }
            char buf[4096];
            size_t n;
            while ((n = ::fread(buf, 1, sizeof buf, f)) > 0) text.append(buf, n);
            ::fclose(f);
        }
        handle.config = VmConfig::fromJson(text);
    } catch (const std::exception& e) {
        LOGE("startVm: invalid configuration: %s", e.what());
        return -2;
    }

    // Materialise the virtual disk if missing (raw sparse image — thin
    // provisioning, no qemu-img needed). Old configs without disk_bytes fall
    // back to a 64 GiB virtual size.
    {
        if (!fileExists(handle.config.diskPath)) {
            long long bytes = handle.config.diskBytes > 0
                ? static_cast<long long>(handle.config.diskBytes)
                : (64LL << 30);
            int dfd = ::open(handle.config.diskPath.c_str(),
                             O_RDWR | O_CREAT | O_CLOEXEC, 0600);
            if (dfd < 0 || ::ftruncate(dfd, static_cast<off_t>(bytes)) != 0) {
                if (dfd >= 0) ::close(dfd);
                LOGE("startVm: cannot create disk %s (%lld bytes)",
                     handle.config.diskPath.c_str(), bytes);
                return -5;
            }
            ::close(dfd);
            LOGI("startVm: created sparse disk %s (%lld bytes virtual)",
                 handle.config.diskPath.c_str(), bytes);
        }
    }

    // Honest backend selection: probe /dev/kvm ourselves — never trust a claim.
    handle.config.kvmAvailable = fileExists("/dev/kvm");
    {
        int fd = ::open("/dev/kvm", O_RDWR | O_CLOEXEC);
        if (fd < 0) handle.config.kvmAvailable = false;
        else ::close(fd);
    }
    handle.backend = handle.config.effectiveBackend();
    handle.id = nextId_++;
    handle.state = VmState::BOOTING;
    handle.startedAtMs = nowMs();

    // A stale QMP socket file from an unclean exit makes QEMU's bind fail and
    // every new connection gets ECONNREFUSED — always start from a clean slate.
    // Also terminate any orphaned engine still holding this VM's disk, so a
    // restart after app death never fails with a write-lock error.
    killStaleEngine(handle.config.qmpSocketPath);
    ::unlink(handle.config.qmpSocketPath.c_str());

    if (!spawn(handle, handle.pid)) {
        LOGE("startVm: spawn failed for %s", handle.config.emulatorName().c_str());
        handle.state = VmState::CRASHED;
        vms_[handle.id] = handle;
        return -3;
    }

    // Negotiate QMP. If the emulator dies or never speaks QMP, fail honestly.
    auto client = std::make_unique<QmpClient>();
    if (!client->connect(handle.config.qmpSocketPath, 5000, handle.pid)) {
        // Did the engine die before opening its socket? (reaped either by the
        // connect watch or by this check)
        int st = 0;
        pid_t w = ::waitpid(static_cast<pid_t>(handle.pid), &st, WNOHANG);
        bool childGone = (w == static_cast<pid_t>(handle.pid)) || (w < 0);
        // The engine can die mid-negotiation (e.g. a ROM load failure lands
        // after the socket is already listening): give it a beat to exit before
        // blaming the QMP channel (-4) instead of the engine itself (-6).
        if (!childGone) {
            ::usleep(400000);
            w = ::waitpid(static_cast<pid_t>(handle.pid), &st, WNOHANG);
            childGone = (w == static_cast<pid_t>(handle.pid));
        }
        LOGE("startVm: QMP negotiation failed (socket %s, childGone=%d, log=%s)",
             handle.config.qmpSocketPath.c_str(), childGone ? 1 : 0,
             lastEngineLogPath_.c_str());
        if (!childGone) ::kill(static_cast<pid_t>(handle.pid), SIGKILL);
        handle.state = VmState::CRASHED;
        vms_[handle.id] = handle;
        return childGone ? -6 : -4;
    }

    std::string state, err;
    if (client->queryStatus(state, err) && state == "running") {
        handle.state = VmState::RUNNING;
    } else {
        handle.state = VmState::BOOTING; // e.g. paused at firmware/ROM, still valid
    }

    qmp_[handle.id] = std::move(client);
    vms_[handle.id] = handle;
    LOGI("startVm: vm %d started (backend=%s, pid=%ld)", handle.id, handle.backend.c_str(), handle.pid);

    // Record the engine PID so a later start can clean up an orphan if the app
    // process dies before it can shut the VM down.
    {
        const std::string pidFile = handle.config.qmpSocketPath + ".pid";
        FILE* pf = ::fopen(pidFile.c_str(), "w");
        if (pf) { ::fprintf(pf, "%ld\n", handle.pid); ::fclose(pf); }
    }
    return handle.id;
}

std::string QemuController::engineLogTail() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (lastEngineLogPath_.empty()) return "";
    FILE* f = ::fopen(lastEngineLogPath_.c_str(), "rb");
    if (!f) return "";
    std::string text;
    char buf[4096];
    size_t n;
    while ((n = ::fread(buf, 1, sizeof buf, f)) > 0) text.append(buf, n);
    ::fclose(f);
    const size_t maxLen = 2000;
    if (text.size() > maxLen) text = text.substr(text.size() - maxLen);
    return text;
}

int QemuController::stopVm(int vmId) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = vms_.find(vmId);
    if (it == vms_.end()) return -1;

    // 1) Graceful ACPI powerdown
    auto q = qmp_.find(vmId);
    if (q != qmp_.end() && q->second->isConnected()) {
        std::string err;
        if (q->second->powerDown(err)) {
            std::string data;
            if (q->second->waitEvent("SHUTDOWN", 15000, data)) {
                it->second.state = VmState::OFF;
                LOGI("stopVm(%d): clean powerdown", vmId);
                return 0;
            }
        }
    }

    // 2) Escalate: SIGTERM, then SIGKILL
    if (it->second.pid > 0) {
        ::kill(static_cast<pid_t>(it->second.pid), SIGTERM);
        for (int i = 0; i < 20; ++i) {
            int status = 0;
            if (::waitpid(static_cast<pid_t>(it->second.pid), &status, WNOHANG) != 0) break;
            ::usleep(100 * 1000);
            if (i == 19) ::kill(static_cast<pid_t>(it->second.pid), SIGKILL);
        }
    }
    qmp_.erase(vmId);
    it->second.state = VmState::OFF;
    ::unlink((it->second.config.qmpSocketPath + ".pid").c_str());
    return 0;
}

int QemuController::pauseVm(int vmId) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto q = qmp_.find(vmId);
    if (q == qmp_.end() || !q->second->isConnected()) return -1;
    std::string err;
    if (!q->second->stop(err)) {
        LOGE("pauseVm(%d): %s", vmId, err.c_str());
        return -1;
    }
    vms_[vmId].state = VmState::PAUSED;
    return 0;
}

int QemuController::resumeVm(int vmId) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto q = qmp_.find(vmId);
    if (q == qmp_.end() || !q->second->isConnected()) return -1;
    std::string err;
    if (!q->second->cont(err)) {
        LOGE("resumeVm(%d): %s", vmId, err.c_str());
        return -1;
    }
    vms_[vmId].state = VmState::RUNNING;
    return 0;
}

// --- Resource governance (85% budget; docs/ARCHITECTURE.md) ----------------

// Balloon the guest toward [megabytes] of resident RAM (QMP "balloon").
int QemuController::vmSetBalloon(int vmId, long megabytes) {
    if (megabytes < 128) megabytes = 128;
    std::lock_guard<std::mutex> lock(mutex_);
    auto q = qmp_.find(vmId);
    if (q == qmp_.end() || !q->second->isConnected()) return -1;
    std::string err;
    if (!q->second->balloon(megabytes * 1024L * 1024L, err)) {
        LOGE("vmSetBalloon(%d): %s", vmId, err.c_str());
        return -1;
    }
    return 0;
}

// Throttle vCPU wall time by [percent] (0 = full speed, 99 = heavy).
int QemuController::vmSetCpuThrottle(int vmId, int percent) {
    if (percent < 0) percent = 0;
    if (percent > 99) percent = 99;
    std::lock_guard<std::mutex> lock(mutex_);
    auto q = qmp_.find(vmId);
    if (q == qmp_.end() || !q->second->isConnected()) return -1;
    std::string err;
    if (!q->second->cpuThrottle(percent, err)) {
        LOGE("vmSetCpuThrottle(%d): %s", vmId, err.c_str());
        return -1;
    }
    throttlePct_[vmId] = percent;
    return 0;
}

int QemuController::vmGetCpuThrottle(int vmId) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = throttlePct_.find(vmId);
    return it == throttlePct_.end() ? 0 : it->second;
}

int QemuController::forceKillVm(int vmId) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = vms_.find(vmId);
    if (it == vms_.end()) return -1;
    if (it->second.pid > 0) {
        ::kill(static_cast<pid_t>(it->second.pid), SIGKILL);
        ::waitpid(static_cast<pid_t>(it->second.pid), nullptr, WNOHANG);
    }
    qmp_.erase(vmId);
    it->second.state = VmState::CRASHED;
    ::unlink((it->second.config.qmpSocketPath + ".pid").c_str());
    return 0;
}

std::string QemuController::statusJson(int vmId) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = vms_.find(vmId);
    if (it == vms_.end()) return "{\"state\":\"unknown\"}";

    // Live-refresh from QMP when connected (guest may have shut itself down).
    auto q = qmp_.find(vmId);
    if (q != qmp_.end() && q->second->isConnected()) {
        std::string state, err;
        if (q->second->queryStatus(state, err)) {
            if (state == "running") it->second.state = VmState::RUNNING;
            else if (state == "paused" || state == "suspended") it->second.state = VmState::PAUSED;
            else if (state == "shutdown") it->second.state = VmState::OFF;
        }
    }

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
       << ",\"backend\":\"" << (it->second.backend.empty() ? "unknown" : it->second.backend) << "\""
       << ",\"pid\":" << it->second.pid
       << ",\"uptime_ms\":" << (it->second.startedAtMs > 0 ? nowMs() - it->second.startedAtMs : 0)
       << "}";
    return os.str();
}

std::string QemuController::performanceJson(int vmId) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = vms_.find(vmId);
    // Telemetry counters are attached in M4 (display bridge + /proc sampling).
    // Until then the schema is stable but values are honestly zero.
    return json::Value(json::Object{
        {"vm_id", vmId},
        {"vcpu_percent", 0.0},
        {"ram_used_bytes", it != vms_.end() ? it->second.config.ramMB * 1024L * 1024L : 0},
        {"backend", it != vms_.end() ? it->second.backend : "unknown"},
        {"uptime_seconds", it != vms_.end() && it->second.startedAtMs > 0
            ? (nowMs() - it->second.startedAtMs) / 1000 : 0},
    }).dump();
}

std::string QemuController::capabilitiesJson() {
    bool kvm = fileExists("/dev/kvm");
    if (kvm) {
        int fd = ::open("/dev/kvm", O_RDWR | O_CLOEXEC);
        if (fd < 0) kvm = false;
        else ::close(fd);
    }
    return json::Value(json::Object{
        {"engine", "androwin"},
        {"engine_version", "0.1.0"},
        {"guest_targets", json::Value(json::Array{
            json::Value("aarch64"), json::Value("x86_64"), json::Value("i386")})},
        {"kvm_accessible", json::Value(kvm)},
        {"default_backend", json::Value(kvm ? "kvm" : "tcg")},
    }).dumpPretty();
}

int QemuController::sendTouch(int vmId, float x, float y, int viewW, int viewH,
                              bool down, bool isMove) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto q = qmp_.find(vmId);
    if (q == qmp_.end() || !q->second->isConnected()) return -1;

    TouchPoint p;
    p.x = x; p.y = y; p.viewWidth = viewW; p.viewHeight = viewH;
    p.down = down; p.isMove = isMove;
    std::string events = InputBridge::touchToQmpEvents(p);

    std::string reply, err;
    return q->second->execute("input-send-event", "{\"events\":" + events + "}", reply, err)
        ? 0 : -2;
}

int QemuController::sendKey(int vmId, int androidKeycode, bool down) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto q = qmp_.find(vmId);
    if (q == qmp_.end() || !q->second->isConnected()) return -1;

    std::string events = InputBridge::keyToQmpEvents(androidKeycode, down);
    if (events == "[]") return 0; // unmapped key: nothing sent, not an error

    std::string reply, err;
    return q->second->execute("input-send-event", "{\"events\":" + events + "}", reply, err)
        ? 0 : -2;
}

int QemuController::saveSnapshot(int vmId, const std::string& tag,
                                 const std::string& stateFile, std::string& err) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto q = qmp_.find(vmId);
    if (q == qmp_.end() || !q->second->isConnected()) {
        err = "VM not connected";
        return -1;
    }
    return SnapshotManager::save(*q->second, tag, stateFile, err) ? 0 : -2;
}

int QemuController::loadSnapshot(int vmId, const std::string& tag,
                                 const std::string& stateFile, std::string& err) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto q = qmp_.find(vmId);
    if (q == qmp_.end() || !q->second->isConnected()) {
        err = "VM not connected";
        return -1;
    }
    return SnapshotManager::load(*q->second, tag, stateFile, err) ? 0 : -2;
}

int QemuController::deleteSnapshot(int vmId, const std::string& tag, std::string& err) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto q = qmp_.find(vmId);
    if (q == qmp_.end() || !q->second->isConnected()) {
        err = "VM not connected";
        return -1;
    }
    return SnapshotManager::remove(*q->second, tag, err) ? 0 : -2;
}

std::string QemuController::listSnapshotsJson(int vmId) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto q = qmp_.find(vmId);
    if (q == qmp_.end() || !q->second->isConnected()) {
        return "{\"error\":\"VM not connected\",\"snapshots\":[]}";
    }
    std::vector<SnapshotInfo> snaps;
    std::string err;
    json::Array arr;
    if (SnapshotManager::list(*q->second, snaps, err)) {
        for (const auto& s : snaps) {
            arr.push_back(json::Value(json::Object{
                {"tag", json::Value(s.tag)},
                {"vm_size_kb", json::Value(s.vmSizeKb)},
                {"date", json::Value(s.date)},
                {"clock", json::Value(s.clock)},
            }));
        }
    }
    return json::Value(json::Object{
        {"snapshots", json::Value(std::move(arr))},
        {"error", json::Value(err)},
    }).dump();
}

} // namespace androwin
