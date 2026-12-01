#include "qmp_client.h"

#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>
#include <poll.h>
#include <fcntl.h>
#include <cstring>

#include <stdexcept>

#include "json.h"

namespace androwin {

QmpClient::~QmpClient() { disconnect(); }

void QmpClient::disconnect() {
    if (fd_ >= 0) {
        ::close(fd_);
        fd_ = -1;
    }
    rxBuffer_.clear();
    pendingEvents_.clear();
}

bool QmpClient::connect(const std::string& socketPath, int timeoutMs, long watchPid) {
    disconnect();

    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    if (socketPath.size() >= sizeof(addr.sun_path)) {
        return false;
    }
    std::strncpy(addr.sun_path, socketPath.c_str(), sizeof(addr.sun_path) - 1);

    // Wait for the server socket to appear (QEMU starts asynchronously).
    // Each attempt uses a FRESH socket: after a failed connect(2) a socket can
    // stay in an error state and refuse further connects (ECONNABORTED), which
    // would silently break every retry.
    int waited = 0;
    while (true) {
        fd_ = ::socket(AF_UNIX, SOCK_STREAM, 0);
        if (fd_ < 0) return false;
        if (::connect(fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0) {
            break; // connected
        }
        ::close(fd_);
        fd_ = -1;

        // Abort early when the emulator process has already died — no point
        // waiting the full timeout for a socket that will never appear.
        if (watchPid > 0) {
            int status = 0;
            if (::waitpid(static_cast<pid_t>(watchPid), &status, WNOHANG) ==
                static_cast<pid_t>(watchPid)) {
                return false;
            }
        }
        if (waited >= timeoutMs) {
            disconnect();
            return false;
        }
        ::usleep(50 * 1000);
        waited += 50;
    }

    // 1) Greeting: {"QMP":{"version":{...},"capabilities":[...]}}
    std::string greeting;
    if (!readMessage(greeting, timeoutMs)) {
        disconnect();
        return false;
    }

    // 2) Capabilities negotiation.
    std::string reply, err;
    if (!execute("qmp_capabilities", "", reply, err)) {
        disconnect();
        return false;
    }
    return true;
}

bool QmpClient::sendLine(const std::string& line) {
    std::string out = line + "\n";
    size_t sent = 0;
    while (sent < out.size()) {
        ssize_t n = ::write(fd_, out.data() + sent, out.size() - sent);
        if (n <= 0) return false;
        sent += static_cast<size_t>(n);
    }
    return true;
}

bool QmpClient::readMessage(std::string& out, int timeoutMs) {
    // QMP messages are single-line JSON terminated by \n. Messages can arrive
    // coalesced in one read (reply + events back-to-back), so keep a persistent
    // RX buffer and return one message per call — never drop trailing bytes.
    out.clear();
    while (true) {
        size_t nl = rxBuffer_.find('\n');
        if (nl != std::string::npos) {
            out = rxBuffer_.substr(0, nl);
            rxBuffer_.erase(0, nl + 1);
            return !out.empty();
        }

        pollfd pfd{fd_, POLLIN, 0};
        int pr = ::poll(&pfd, 1, timeoutMs);
        if (pr <= 0) return false; // timeout or error

        char buf[4096];
        ssize_t n = ::read(fd_, buf, sizeof(buf));
        if (n <= 0) return false;
        rxBuffer_.append(buf, static_cast<size_t>(n));

        // Bound the wait across loops so a timeout always eventually fires.
        if (timeoutMs > 0) {
            timeoutMs = timeoutMs > 100 ? timeoutMs - 100 : 0;
        }
    }
}

bool QmpClient::execute(const std::string& command,
                        const std::string& argumentsJson,
                        std::string& replyJson,
                        std::string& errorOut) {
    if (fd_ < 0) {
        errorOut = "QMP: not connected";
        return false;
    }

    std::string msg = "{\"execute\":\"" + command + "\"";
    if (!argumentsJson.empty()) {
        msg += ",\"arguments\":" + argumentsJson;
    }
    msg += "}";

    if (!sendLine(msg)) {
        errorOut = "QMP: send failed";
        return false;
    }

    // Read until we get a reply to *our* command (skip async events).
    for (int attempt = 0; attempt < 32; ++attempt) {
        std::string raw;
        if (!readMessage(raw, 5000)) {
            errorOut = "QMP: no reply to " + command;
            return false;
        }

        json::Value parsed;
        try {
            parsed = json::Value::parse(raw);
        } catch (const std::exception& e) {
            errorOut = std::string("QMP: bad JSON: ") + e.what();
            return false;
        }

        if (parsed.has("event")) {
            // Async event interleaved with the reply — queue it, keep reading.
            pendingEvents_.emplace_back(parsed["event"].asString(),
                                        parsed["data"].isObject() ? parsed["data"].dump() : "{}");
            continue;
        }

        if (parsed.has("error")) {
            errorOut = "QMP error: " + parsed["error"].dump();
            return false;
        }
        if (parsed.has("return")) {
            const auto& ret = parsed["return"];
            replyJson = ret.isObject() || ret.isArray() ? ret.dump()
                        : ret.isString() ? ret.asString()
                        : ret.dump();
            return true;
        }
    }
    errorOut = "QMP: too many events while waiting for reply";
    return false;
}

bool QmpClient::powerDown(std::string& err) {
    std::string reply;
    return execute("system_powerdown", "", reply, err);
}

bool QmpClient::stop(std::string& err) {
    std::string reply;
    return execute("stop", "", reply, err);
}

bool QmpClient::cont(std::string& err) {
    std::string reply;
    return execute("cont", "", reply, err);
}

bool QmpClient::balloon(long bytes, std::string& err) {
    std::string reply;
    return execute("balloon", "{\"value\":" + std::to_string(bytes) + "}", reply, err);
}

bool QmpClient::cpuThrottle(int percent, std::string& err) {
    if (percent < 0) percent = 0;
    if (percent > 99) percent = 99;
    std::string reply;
    return execute("human-monitor-command",
                   "{\"command-line\":\"cpu_throttle " + std::to_string(percent) + "\"}",
                   reply, err);
}

bool QmpClient::queryStatus(std::string& stateOut, std::string& err) {
    std::string reply;
    if (!execute("query-status", "", reply, err)) return false;
    try {
        auto v = json::Value::parse(reply);
        stateOut = v["status"].asString();
        if (stateOut.empty()) stateOut = reply;
    } catch (const std::exception&) {
        stateOut = reply;
    }
    return true;
}

bool QmpClient::waitEvent(const std::string& eventName, int timeoutMs, std::string& dataJson) {
    // Check events queued during earlier command exchanges first.
    for (auto it = pendingEvents_.begin(); it != pendingEvents_.end(); ++it) {
        if (it->first == eventName) {
            dataJson = it->second;
            pendingEvents_.erase(it);
            return true;
        }
    }

    int waited = 0;
    while (waited < timeoutMs) {
        std::string raw;
        if (!readMessage(raw, 250)) {
            waited += 250;
            continue;
        }
        try {
            auto v = json::Value::parse(raw);
            if (v["event"].asString() == eventName) {
                dataJson = v["data"].isObject() ? v["data"].dump() : "{}";
                return true;
            }
        } catch (const std::exception&) {
            // ignore malformed frames
        }
        waited += 10;
    }
    return false;
}

} // namespace androwin
