#pragma once

// Engine package verifier: every component in the stage-2 engine package must
// match the SHA-256 recorded in the signed manifest before the app uses it.
// A tampered or incomplete package is rejected — the engine never loads
// unverified binaries.

#include <string>
#include <vector>

namespace androwin {

struct ComponentResult {
    std::string name;
    bool required = false;
    bool present = false;
    bool hashMatches = false;
    std::string expectedHash;
    std::string actualHash;
};

struct VerificationResult {
    bool ok = false;               // all required components present + matching
    std::string manifestPath;
    std::string engineVersion;
    std::vector<ComponentResult> components;
    std::string error;             // parse/IO errors

    std::string toJson() const;
};

class ManifestVerifier {
public:
    // Verify [packageDir] against [manifestFile] (manifest.json format —
    // see engine-manifest/manifest.template.json). Never throws.
    static VerificationResult verify(const std::string& manifestFile,
                                     const std::string& packageDir);

    // Generate a manifest for a staged package directory (release tooling).
    static std::string generate(const std::string& packageDir,
                                const std::string& productName,
                                const std::string& version);
};

} // namespace androwin
