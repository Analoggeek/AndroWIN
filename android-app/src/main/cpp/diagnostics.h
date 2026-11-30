#pragma once

// Troubleshooting engine: real environment checks for the AndroWIN app.
// Every check inspects actual state (files, device nodes, storage) — the
// result is "ok", "warn" (works with reduced capability) or "fail" (blocks
// the corresponding feature). Nothing is guessed from device branding.

#include <string>
#include <vector>

namespace androwin {

struct DiagnosticCheck {
    std::string id;
    std::string status;  // "ok" | "warn" | "fail"
    std::string message;
};

class Diagnostics {
public:
    // engineDir: extracted stage-2 engine components (qemu-system-*).
    // firmwareDir: UEFI firmware images (QEMU_EFI.fd / OVMF.fd).
    // dataDir: app data dir (for storage headroom checks).
    // manifestFile: engine manifest.json ("" skips the verification check).
    static std::vector<DiagnosticCheck> run(const std::string& engineDir,
                                            const std::string& firmwareDir,
                                            const std::string& dataDir,
                                            const std::string& manifestFile);

    static std::string runToJson(const std::string& engineDir,
                                 const std::string& firmwareDir,
                                 const std::string& dataDir,
                                 const std::string& manifestFile);
};

} // namespace androwin
