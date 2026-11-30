#include "perf_sampler.h"

#include <cstdio>
#include <chrono>
#include <dirent.h>

#include "json.h"

namespace androwin {

namespace {

bool readFirstLine(const std::string& path, std::string& out) {
    FILE* f = fopen(path.c_str(), "r");
    if (!f) return false;
    char buf[512];
    bool ok = fgets(buf, sizeof buf, f) != nullptr;
    fclose(f);
    if (ok) {
        out = buf;
        while (!out.empty() && (out.back() == '\n' || out.back() == '\r')) out.pop_back();
    }
    return ok;
}

long parseMeminfoKb(const std::string& line) {
    // e.g. "MemAvailable:    1234567 kB"
    size_t colon = line.find(':');
    if (colon == std::string::npos) return -1;
    return atol(line.c_str() + colon + 1);
}

// Sum of all CPU jiffies + idle jiffies from /proc/stat's first line.
bool readCpuJiffies(long& total, long& idle) {
    std::string line;
    if (!readFirstLine("/proc/stat", line)) return false;
    // cpu  user nice system idle iowait irq softirq steal ...
    long user = 0, nice = 0, system = 0, idleVal = 0, iowait = 0;
    long irq = 0, softirq = 0, steal = 0;
    int n = sscanf(line.c_str(), "cpu %ld %ld %ld %ld %ld %ld %ld %ld",
                   &user, &nice, &system, &idleVal, &iowait, &irq, &softirq, &steal);
    if (n < 4) return false;
    idle = idleVal + iowait;
    total = user + nice + system + idleVal + iowait + irq + softirq + steal;
    return true;
}

// utime+stime jiffies for a pid from /proc/<pid>/stat (fields 14, 15).
bool readPidJiffies(long pid, long& jiffies) {
    std::string path = "/proc/" + std::to_string(pid) + "/stat";
    std::string line;
    if (!readFirstLine(path, line)) return false;
    // comm may contain spaces/parens — skip past the last ')'
    size_t rp = line.rfind(')');
    if (rp == std::string::npos) return false;
    long utime = 0, stime = 0;
    // after ") ": state ppid pgrp session tty_nr tpgid flags minflt cminflt
    // majflt cmajflt utime stime ...
    int state;
    long ppid, pgrp, session, tty, tpgid;
    unsigned long flags;
    long minflt, cminflt, majflt, cmajflt;
    int n = sscanf(line.c_str() + rp + 1,
                   " %d %ld %ld %ld %ld %ld %lu %ld %ld %ld %ld %ld %ld",
                   &state, &ppid, &pgrp, &session, &tty, &tpgid, &flags,
                   &minflt, &cminflt, &majflt, &cmajflt, &utime, &stime);
    if (n < 13) return false;
    jiffies = utime + stime;
    return true;
}

double readHottestThermal() {
    double hottest = -1;
    DIR* d = opendir("/sys/class/thermal");
    if (!d) return -1;
    while (dirent* ent = readdir(d)) {
        std::string name = ent->d_name;
        if (name.rfind("thermal_zone", 0) != 0) continue;
        std::string line;
        if (readFirstLine("/sys/class/thermal/" + name + "/temp", line)) {
            double milli = atof(line.c_str());
            double deg = milli / 1000.0;
            if (deg > 0 && deg > hottest) hottest = deg;
        }
    }
    closedir(d);
    return hottest;
}

} // namespace

std::string PerfSample::toJson() const {
    return json::Value(json::Object{
        {"host_cpu_percent", json::Value(hostCpuPercent)},
        {"mem_total_kb", json::Value(memTotalKb)},
        {"mem_available_kb", json::Value(memAvailableKb)},
        {"vm_pid", json::Value(vmPid)},
        {"vm_cpu_percent", json::Value(vmCpuPercent)},
        {"thermal_c", json::Value(thermalC)},
        {"timestamp_ms", json::Value(timestampMs)},
    }).dump();
}

PerfSample PerfSampler::sample(long vmPid) {
    PerfSample s;
    s.timestampMs = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    s.vmPid = vmPid;

    long total = 0, idle = 0;
    if (readCpuJiffies(total, idle)) {
        if (lastTotalJiffies_ >= 0 && total > lastTotalJiffies_ && lastHostSampleMs_ > 0) {
            long dTotal = total - lastTotalJiffies_;
            long dIdle = idle - lastIdleJiffies_;
            s.hostCpuPercent = 100.0 * (double)(dTotal - dIdle) / (double)dTotal;
            if (s.hostCpuPercent < 0) s.hostCpuPercent = 0;
            if (s.hostCpuPercent > 100) s.hostCpuPercent = 100;
        }
        lastTotalJiffies_ = total;
        lastIdleJiffies_ = idle;
        lastHostSampleMs_ = s.timestampMs;
    }

    std::string line;
    if (readFirstLine("/proc/meminfo", line)) {
        // meminfo is multi-line; read the fields we need by scanning the file
        FILE* f = fopen("/proc/meminfo", "r");
        if (f) {
            char buf[256];
            while (fgets(buf, sizeof buf, f)) {
                std::string l(buf);
                if (l.rfind("MemTotal:", 0) == 0) s.memTotalKb = parseMeminfoKb(l);
                else if (l.rfind("MemAvailable:", 0) == 0) s.memAvailableKb = parseMeminfoKb(l);
            }
            fclose(f);
        }
    }

    if (vmPid > 0) {
        long j = 0;
        if (readPidJiffies(vmPid, j)) {
            if (lastVmJiffies_ >= 0 && j >= lastVmJiffies_ && lastVmSampleMs_ > 0 &&
                s.timestampMs > lastVmSampleMs_) {
                // jiffies -> seconds (clk_tck = 100 on Android/Linux), then
                // normalize over the wall-clock delta between samples.
                double dtSec = (s.timestampMs - lastVmSampleMs_) / 1000.0;
                if (dtSec > 0) {
                    double cpuSec = (j - lastVmJiffies_) / 100.0;
                    s.vmCpuPercent = cpuSec / dtSec * 100.0;
                    if (s.vmCpuPercent < 0) s.vmCpuPercent = 0;
                }
            }
            lastVmJiffies_ = j;
            lastVmSampleMs_ = s.timestampMs;
        }
    }

    s.thermalC = readHottestThermal();
    return s;
}

} // namespace androwin
