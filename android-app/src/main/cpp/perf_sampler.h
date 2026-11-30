#pragma once

// Performance sampler: real host telemetry from /proc and /sys.
// No root needed — everything here is readable by an ordinary app UID:
//   /proc/stat            host CPU jiffies
//   /proc/meminfo         memory counters
//   /proc/<pid>/stat      a VM process's CPU time (when QEMU is running)
//   /sys/class/thermal    thermal zone temperatures
// The VM-side counters (vCPU %, guest FPS) come from QMP in later milestones;
// this sampler reports the *host* side with zero fabrication.

#include <string>

namespace androwin {

struct PerfSample {
    double hostCpuPercent = 0;   // across all cores, since last sample
    long memTotalKb = 0;
    long memAvailableKb = 0;
    long vmPid = -1;
    double vmCpuPercent = 0;     // VM process CPU%, since last sample
    double thermalC = -1;        // millidegC / 1000, or -1 if unavailable
    long timestampMs = 0;

    std::string toJson() const;
};

class PerfSampler {
public:
    // Take a sample. For VM sampling pass the QEMU pid (from VmHandle).
    // CPU percentages require a previous sample (first call reports 0).
    PerfSample sample(long vmPid = -1);

private:
    long lastTotalJiffies_ = -1;
    long lastIdleJiffies_ = -1;
    long lastVmJiffies_ = -1;
    long lastVmSampleMs_ = -1;
    long lastHostSampleMs_ = -1;
};

} // namespace androwin
