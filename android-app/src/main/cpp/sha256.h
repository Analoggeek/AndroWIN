#pragma once

// Self-contained SHA-256 (FIPS 180-4). Used to verify engine packages and
// ISO imports in the native engine — no OpenSSL dependency inside the app.
// Host tests cross-check every digest against Python hashlib.

#include <array>
#include <cstdint>
#include <cstddef>
#include <string>

namespace androwin {

class Sha256 {
public:
    Sha256() { reset(); }

    void update(const void* data, size_t len);
    void update(const std::string& s) { update(s.data(), s.size()); }

    // Finalize and return the 32-byte digest. The object must be reset()
    // before reuse.
    std::array<uint8_t, 32> digest();

    std::string hexDigest(); // lowercase hex, 64 chars

    void reset();

    // One-shot helpers
    static std::string hexOf(const void* data, size_t len);
    static std::string hexOfFile(const std::string& path); // "" on read error

private:
    void processBlock(const uint8_t* block);

    uint32_t state_[8];
    uint64_t bitLen_ = 0;
    uint8_t buffer_[64];
    size_t bufferLen_ = 0;
};

} // namespace androwin
