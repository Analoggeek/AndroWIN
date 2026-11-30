#pragma once

// VM snapshot manager: atomic VM-state snapshots via QMP.
//
// Uses QEMU's snapshot API (snapshot-save / snapshot-load / snapshot-delete),
// each an async job that we drive to completion with job-wait. Listing uses
// the HMP "info snapshots" view, parsed into structured entries. All
// operations report honest errors — a failed job is never a silent success.

#include <string>
#include <vector>

#include "qmp_client.h"

namespace androwin {

struct SnapshotInfo {
    std::string tag;
    long vmSizeKb = 0;
    std::string date;   // "YYYY-MM-DD HH:MM:SS"
    std::string clock;  // guest clock at snapshot time
};

class SnapshotManager {
public:
    // Save the running VM state (+ disk snapshot) under [tag].
    // [stateFile] is where QEMU stores the VM-state image (app-private).
    static bool save(QmpClient& qmp, const std::string& tag,
                     const std::string& stateFile, std::string& err);

    // Restore a previously saved snapshot.
    static bool load(QmpClient& qmp, const std::string& tag,
                     const std::string& stateFile, std::string& err);

    // Delete a snapshot (state file is removed by QEMU).
    static bool remove(QmpClient& qmp, const std::string& tag, std::string& err);

    // List snapshots of the VM's disk(s).
    static bool list(QmpClient& qmp, std::vector<SnapshotInfo>& out, std::string& err);

    // Parse "info snapshots" HMP output (exposed for unit testing).
    static std::vector<SnapshotInfo> parseInfoSnapshots(const std::string& hmpOutput);
};

} // namespace androwin
