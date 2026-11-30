#include "vm_snapshot.h"

#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "json.h"

namespace androwin {

namespace {

std::string jobIdFor(const std::string& op, const std::string& tag) {
    std::string safe;
    for (char c : tag) safe += (isalnum((unsigned char)c) || c == '-' || c == '_') ? c : '_';
    return "snap-" + op + "-" + safe;
}

} // namespace

bool SnapshotManager::save(QmpClient& qmp, const std::string& tag,
                           const std::string& stateFile, std::string& err) {
    if (tag.empty()) {
        err = "snapshot tag must not be empty";
        return false;
    }
    std::string jobId = jobIdFor("save", tag);
    auto args = json::Value(json::Object{
        {"job-id", json::Value(jobId)},
        {"tag", json::Value(tag)},
        {"vmstate", json::Value(stateFile)},
        {"devices", json::Value(json::Array{json::Value("virtiodisk0")})},
    }).dump();

    std::string reply;
    if (!qmp.execute("snapshot-save", args, reply, err)) return false;
    if (!qmp.execute("job-wait", "{\"id\":\"" + jobId + "\"}", reply, err)) {
        err = "snapshot-save job did not complete: " + err;
        return false;
    }
    return true;
}

bool SnapshotManager::load(QmpClient& qmp, const std::string& tag,
                           const std::string& stateFile, std::string& err) {
    if (tag.empty()) {
        err = "snapshot tag must not be empty";
        return false;
    }
    std::string jobId = jobIdFor("load", tag);
    auto args = json::Value(json::Object{
        {"job-id", json::Value(jobId)},
        {"tag", json::Value(tag)},
        {"vmstate", json::Value(stateFile)},
    }).dump();

    std::string reply;
    if (!qmp.execute("snapshot-load", args, reply, err)) return false;
    if (!qmp.execute("job-wait", "{\"id\":\"" + jobId + "\"}", reply, err)) {
        err = "snapshot-load job did not complete: " + err;
        return false;
    }
    return true;
}

bool SnapshotManager::remove(QmpClient& qmp, const std::string& tag, std::string& err) {
    if (tag.empty()) {
        err = "snapshot tag must not be empty";
        return false;
    }
    std::string jobId = jobIdFor("del", tag);
    auto args = json::Value(json::Object{
        {"job-id", json::Value(jobId)},
        {"tag", json::Value(tag)},
    }).dump();

    std::string reply;
    if (!qmp.execute("snapshot-delete", args, reply, err)) return false;
    if (!qmp.execute("job-wait", "{\"id\":\"" + jobId + "\"}", reply, err)) {
        err = "snapshot-delete job did not complete: " + err;
        return false;
    }
    return true;
}

std::vector<SnapshotInfo> SnapshotManager::parseInfoSnapshots(const std::string& hmp) {
    std::vector<SnapshotInfo> out;
    // Typical HMP layout:
    //   Snapshot list: VM state
    //   ID        TAG               VM SIZE        DATE           VM CLOCK
    //   1         first                0 2026-11-30 10:00:00   00:00:05.123
    size_t pos = 0;
    while (pos < hmp.size()) {
        size_t nl = hmp.find('\n', pos);
        std::string line = hmp.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos);
        pos = nl == std::string::npos ? hmp.size() : nl + 1;

        int id = 0;
        char tag[128] = {0}, size[64] = {0}, date[32] = {0}, time[32] = {0}, clock[64] = {0};
        int n = sscanf(line.c_str(), " %d %127s %63s %31s %31s %63s",
                       &id, tag, size, date, time, clock);
        if (n >= 6 && id > 0) {
            SnapshotInfo info;
            info.tag = tag;
            // VM SIZE like "12M" or "0"
            double v = atof(size);
            char suffix = size[strlen(size) - 1];
            if (suffix == 'G' || suffix == 'g') v *= 1024 * 1024;
            else if (suffix == 'M' || suffix == 'm') v *= 1024;
            else if (suffix == 'K' || suffix == 'k') v *= 1;
            info.vmSizeKb = (long)v;
            info.date = std::string(date) + " " + time;
            info.clock = clock;
            out.push_back(info);
        }
    }
    return out;
}

bool SnapshotManager::list(QmpClient& qmp, std::vector<SnapshotInfo>& out, std::string& err) {
    std::string reply;
    if (!qmp.execute("human-monitor-command",
                     "{\"command-line\":\"info snapshots\"}", reply, err)) {
        return false;
    }
    out = parseInfoSnapshots(reply);
    return true;
}

} // namespace androwin
