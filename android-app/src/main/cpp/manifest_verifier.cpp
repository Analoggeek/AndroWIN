#include "manifest_verifier.h"

#include <cstdio>
#include <dirent.h>
#include <sys/stat.h>

#include <algorithm>

#include "json.h"
#include "sha256.h"

namespace androwin {

namespace {

bool readFile(const std::string& path, std::string& out) {
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) return false;
    char buf[8192];
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0) out.append(buf, n);
    fclose(f);
    return true;
}

bool isPlaceholder(const std::string& hash) {
    return hash.empty() || hash == "GENERATED_AT_RELEASE";
}

} // namespace

std::string VerificationResult::toJson() const {
    json::Array comps;
    for (const auto& c : components) {
        comps.push_back(json::Value(json::Object{
            {"name", json::Value(c.name)},
            {"required", json::Value(c.required)},
            {"present", json::Value(c.present)},
            {"hash_matches", json::Value(c.hashMatches)},
            {"expected_sha256", json::Value(c.expectedHash)},
            {"actual_sha256", json::Value(c.actualHash)},
        }));
    }
    return json::Value(json::Object{
        {"ok", json::Value(ok)},
        {"manifest_path", json::Value(manifestPath)},
        {"engine_version", json::Value(engineVersion)},
        {"error", json::Value(error)},
        {"components", json::Value(std::move(comps))},
    }).dumpPretty();
}

VerificationResult ManifestVerifier::verify(const std::string& manifestFile,
                                            const std::string& packageDir) {
    VerificationResult result;
    result.manifestPath = manifestFile;

    std::string text;
    if (!readFile(manifestFile, text)) {
        result.error = "manifest not readable: " + manifestFile;
        return result;
    }

    json::Value manifest;
    try {
        manifest = json::Value::parse(text);
    } catch (const std::exception& e) {
        result.error = std::string("manifest parse error: ") + e.what();
        return result;
    }

    result.engineVersion = manifest["engine_version"].asString();

    bool allRequiredOk = true;
    for (const auto& item : manifest["components"].asArray()) {
        ComponentResult comp;
        comp.name = item["name"].asString();
        comp.required = item["required"].asBool(true);
        comp.expectedHash = item["sha256"].asString();

        std::string path = packageDir + "/" + comp.name;
        struct stat st{};
        comp.present = stat(path.c_str(), &st) == 0;

        if (comp.present) {
            comp.actualHash = Sha256::hexOfFile(path);
            if (isPlaceholder(comp.expectedHash)) {
                // Pre-release manifest entries are placeholders: presence is
                // checked but the release pipeline must fill real hashes
                // (scripts/verify-dependencies.sh --write-manifest).
                comp.hashMatches = true;
            } else {
                comp.hashMatches = comp.actualHash == comp.expectedHash;
            }
        }

        if (comp.required && (!comp.present || !comp.hashMatches)) {
            allRequiredOk = false;
        }
        result.components.push_back(comp);
    }

    result.ok = allRequiredOk;
    return result;
}

std::string ManifestVerifier::generate(const std::string& packageDir,
                                       const std::string& productName,
                                       const std::string& version) {
    json::Array comps;

    // Component files live flat in the package dir and/or firmware/ subdir.
    std::vector<std::string> dirs = {packageDir, packageDir + "/firmware"};
    for (const auto& dir : dirs) {
        DIR* d = opendir(dir.c_str());
        if (!d) continue;
        while (dirent* ent = readdir(d)) {
            std::string name = ent->d_name;
            if (name == "." || name == "..") continue;
            std::string full = dir + "/" + name;
            struct stat st{};
            if (stat(full.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) continue;

            comps.push_back(json::Value(json::Object{
                {"name", json::Value(name)},
                {"required", json::Value(true)},
                {"sha256", json::Value(Sha256::hexOfFile(full))},
            }));
        }
        closedir(d);
    }

    // Stable order for reproducible manifests.
    std::sort(comps.begin(), comps.end(), [](const json::Value& a, const json::Value& b) {
        return a["name"].asString() < b["name"].asString();
    });

    return json::Value(json::Object{
        {"product", json::Value(productName)},
        {"engine_version", json::Value(version)},
        {"host_architecture", json::Value("arm64-v8a")},
        {"guest_architectures", json::Value(json::Array{
            json::Value("aarch64"), json::Value("x86_64"), json::Value("i386")})},
        {"components", json::Value(std::move(comps))},
    }).dumpPretty();
}

} // namespace androwin
