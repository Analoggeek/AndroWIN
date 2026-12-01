#pragma once

// QMP (QEMU Machine Protocol) client — real AF_UNIX implementation.
// Protocol: greeting {"QMP":{...}} -> {"execute":"qmp_capabilities"} ->
//           {"execute":"<cmd>","arguments":{...}} -> {"return":...}|{"error":...}
// Events arrive asynchronously as {"event":"...","data":{...},"timestamp":{...}}.

#include <string>
#include <functional>
#include <utility>
#include <vector>

namespace androwin {

class QmpClient {
public:
    QmpClient() = default;
    ~QmpClient();

    QmpClient(const QmpClient&) = delete;
    QmpClient& operator=(const QmpClient&) = delete;

    // Connect to a QMP unix socket, read the greeting and negotiate
    // capabilities. Returns true on a fully negotiated session. When
    // [watchPid] > 0 the wait aborts as soon as that process exits (the
    // emulator died before opening its control socket).
    bool connect(const std::string& socketPath, int timeoutMs = 5000,
                 long watchPid = -1);

    void disconnect();
    bool isConnected() const { return fd_ >= 0; }

    // Execute a command with optional JSON arguments object text.
    // On success fills [replyJson] with the "return" payload and returns true.
    // On protocol/transport error returns false and fills [errorOut].
    bool execute(const std::string& command,
                 const std::string& argumentsJson,
                 std::string& replyJson,
                 std::string& errorOut);

    // Convenience wrappers used by the lifecycle controller.
    bool powerDown(std::string& err);   // system_powerdown (ACPI)
    bool stop(std::string& err);        // pause
    bool cont(std::string& err);        // resume

    // --- Resource governance (see ResourceGovernor on the app side) ----
    // Set the guest memory balloon target in bytes. Requires the
    // virtio-balloon-pci device in the VM argv.
    bool balloon(long bytes, std::string& err);
    // HMP passthrough: throttle all vCPUs by [percent] of wall time
    // (0 = full speed, 99 = maximum throttle). Clamped to 0..99.
    bool cpuThrottle(int percent, std::string& err);
    bool queryStatus(std::string& stateOut, std::string& err);

    // Read pending events without blocking forever. Returns false on timeout.
    // Events observed while waiting for command replies are queued and
    // returned here first (QEMU may interleave events with replies).
    bool waitEvent(const std::string& eventName, int timeoutMs, std::string& dataJson);

private:
    bool sendLine(const std::string& line);
    bool readMessage(std::string& out, int timeoutMs);

    int fd_ = -1;
    std::string rxBuffer_;
    std::vector<std::pair<std::string, std::string>> pendingEvents_;
};

} // namespace androwin
