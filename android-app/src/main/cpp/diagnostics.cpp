#include "diagnostics.h"

#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>
#include <fcntl.h>
#include <cstdio>

#include "json.h"
#include "manifest_verifier.h"

namespace androwin {

namespace {

bool fileExists(const std::string& path) {
    struct stat st{};
    return stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode);
}

DiagnosticCheck kvmCheck() {
    int fd = ::open("/dev/kvm", O_RDWR | O_CLOEXEC);
    if (fd >= 0) {
        ::close(fd);
        return {"kvm.access", "ok",
                "KVM is accessible — hardware acceleration available for ARM64 guests."};
    }
    return {"kvm.access", "warn",
            "KVM not accessible (normal on stock Android). VMs run on QEMU TCG "
            "emulation — slower but fully functional; no root required."};
}

DiagnosticCheck storageCheck(const std::string& dataDir) {
    struct statvfs vfs{};
    if (dataDir.empty() || statvfs(dataDir.c_str(), &vfs) != 0) {
        return {"storage.free", "warn", "Storage headroom could not be measured."};
    }
    unsigned long long freeBytes =
        (unsigned long long)vfs.f_bavail * (unsigned long long)vfs.f_frsize;
    unsigned long long gb = 1024ull * 1024 * 1024;
    char msg[160];
    snprintf(msg, sizeof msg, "Free storage: %llu GB.", freeBytes / gb);
    if (freeBytes >= 8 * gb) {
        return {"storage.free", "ok", msg};
    }
    if (freeBytes >= 2 * gb) {
        return {"storage.free", "warn",
                std::string(msg) + " Tight for a Windows VM — free up space or use a smaller disk."};
    }
    return {"storage.free", "fail",
            std::string(msg) + " Not enough for a Windows VM (tens of GB required)."};
}

} // namespace

std::vector<DiagnosticCheck> Diagnostics::run(const std::string& engineDir,
                                              const std::string& firmwareDir,
                                              const std::string& dataDir,
                                              const std::string& manifestFile) {
    std::vector<DiagnosticCheck> checks;

    checks.push_back(kvmCheck());

    // Engine components (stage-2 package). The release package keeps the
    // binaries under components/; the host test suite uses a flat dir —
    // accept either layout.
    if (fileExists(engineDir + "/components/qemu-system-aarch64") ||
        fileExists(engineDir + "/qemu-system-aarch64")) {
        checks.push_back({"engine.qemu", "ok",
                          "QEMU engine installed (qemu-system-aarch64 present)."});
    } else {
        checks.push_back({"engine.qemu", "fail",
                          "QEMU engine not installed. Complete the first-launch engine "
                          "download before starting a VM."});
    }

    // Firmware
    if (fileExists(firmwareDir + "/QEMU_EFI.fd")) {
        checks.push_back({"firmware.arm64", "ok", "ARM64 UEFI firmware (QEMU_EFI.fd) present."});
    } else {
        checks.push_back({"firmware.arm64", "fail",
                          "ARM64 UEFI firmware missing — Windows ARM64 VMs cannot boot."});
    }
    if (fileExists(firmwareDir + "/OVMF.fd")) {
        checks.push_back({"firmware.x64", "ok", "x64 UEFI firmware (OVMF.fd) present."});
    } else {
        checks.push_back({"firmware.x64", "warn",
                          "x64 UEFI firmware (OVMF.fd) missing — only needed for x86/x64 guests."});
    }

    checks.push_back(storageCheck(dataDir));

    // Engine package verification
    if (manifestFile.empty() || !fileExists(manifestFile)) {
        checks.push_back({"manifest.verify", "warn",
                          "No engine manifest found — engine package is unverified."});
    } else {
        auto result = ManifestVerifier::verify(manifestFile, engineDir);
        if (result.ok) {
            checks.push_back({"manifest.verify", "ok",
                              "Engine package verified against its SHA-256 manifest."});
        } else {
            checks.push_back({"manifest.verify", "fail",
                              "Engine package failed verification: " +
                                  (result.error.empty() ? std::string("hash mismatch or missing component")
                                                        : result.error)});
        }
    }

    return checks;
}

std::string Diagnostics::runToJson(const std::string& engineDir,
                                   const std::string& firmwareDir,
                                   const std::string& dataDir,
                                   const std::string& manifestFile) {
    auto checks = run(engineDir, firmwareDir, dataDir, manifestFile);
    json::Array arr;
    int ok = 0, warn = 0, fail = 0;
    for (const auto& c : checks) {
        if (c.status == "ok") ++ok;
        else if (c.status == "warn") ++warn;
        else ++fail;
        arr.push_back(json::Value(json::Object{
            {"id", json::Value(c.id)},
            {"status", json::Value(c.status)},
            {"message", json::Value(c.message)},
        }));
    }
    return json::Value(json::Object{
        {"checks", json::Value(std::move(arr))},
        {"summary", json::Value(json::Object{
            {"ok", json::Value(ok)},
            {"warn", json::Value(warn)},
            {"fail", json::Value(fail)},
        })},
    }).dumpPretty();
}

} // namespace androwin
