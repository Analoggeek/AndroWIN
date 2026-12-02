#include "iso_inspector.h"

#include <cstdio>
#include <cstring>
#include <set>
#include <vector>

#include "json.h"

namespace androwin {

namespace {

constexpr long SECTOR = 2048;
constexpr long PVD_SECTOR = 16;

struct File {
    FILE* f = nullptr;
    explicit File(const std::string& path) : f(::fopen(path.c_str(), "rb")) {}
    ~File() { if (f) ::fclose(f); }
    bool ok() const { return f != nullptr; }
    bool readAt(long offset, void* buf, size_t len) const {
        return f && ::fseek(f, offset, SEEK_SET) == 0 && ::fread(buf, 1, len, f) == len;
    }
};

uint32_t le32(const unsigned char* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
uint16_t le16(const unsigned char* p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

// Parse MZ -> PE machine type from a buffer that starts with the loader image.
std::string peMachineFromImage(const unsigned char* data, size_t len) {
    if (len < 0x40 || data[0] != 'M' || data[1] != 'Z') return "";
    uint32_t peOff = le32(data + 0x3C);
    if (peOff + 6 >= len) return "";
    const unsigned char* pe = data + peOff;
    if (pe[0] != 'P' || pe[1] != 'E' || pe[2] != 0 || pe[3] != 0) return "";
    uint16_t machine = le16(pe + 4);
    switch (machine) {
        case 0xAA64: return "AA64";
        case 0x8664: return "8664";
        case 0x014C: return "014C";
        default: {
            char buf[8];
            snprintf(buf, sizeof buf, "%04X", machine);
            return buf;
        }
    }
}

struct DirEntry {
    std::string name;      // upper-case, version suffix stripped
    uint32_t extentLba = 0;
    uint32_t dataLen = 0;
    bool isDir = false;
};

// Parse one directory sector-range into entries.
void parseDirectory(const File& iso, uint32_t lba, uint32_t len,
                    std::vector<DirEntry>& out) {
    std::vector<unsigned char> buf(len);
    if (!iso.readAt(static_cast<long>(lba) * SECTOR, buf.data(), len)) return;

    size_t pos = 0;
    while (pos < len) {
        unsigned char recLen = buf[pos];
        if (recLen == 0) {
            // records don't span sectors; skip to next sector boundary
            size_t next = ((pos / SECTOR) + 1) * SECTOR;
            if (next <= pos) break;
            pos = next;
            continue;
        }
        if (pos + recLen > len) break;

        const unsigned char* r = buf.data() + pos;
        DirEntry e;
        e.extentLba = le32(r + 2);
        e.dataLen = le32(r + 10);
        e.isDir = (r[25] & 0x02) != 0;
        unsigned char nameLen = r[32];
        if (nameLen > 0 && pos + 33 + nameLen <= len) {
            e.name.assign(reinterpret_cast<const char*>(r + 33), nameLen);
            // strip ";1" version suffix
            auto semi = e.name.find(';');
            if (semi != std::string::npos) e.name.erase(semi);
        }
        if (!e.name.empty() && e.name != "\x00" && e.name != "\x01") {
            out.push_back(e);
        }
        pos += recLen;
    }
}

std::string upper(std::string s) {
    for (auto& c : s) c = static_cast<char>(::toupper(static_cast<unsigned char>(c)));
    return s;
}

// Recursively walk the ISO tree looking for EFI boot loaders. Depth-limited.
bool walkForBootLoader(const File& iso, uint32_t lba, uint32_t len,
                       const std::string& pathPrefix, int depth,
                       std::string& foundPath, std::string& foundMachine,
                       unsigned char* headBuf, size_t headLen) {
    if (depth > 6) return false;
    std::vector<DirEntry> entries;
    parseDirectory(iso, lba, len, entries);

    for (const auto& e : entries) {
        std::string fullPath = pathPrefix + "/" + e.name;
        std::string upName = upper(e.name);
        std::string upPath = upper(fullPath);

        if (!e.isDir &&
            (upName == "BOOTAA64.EFI" || upName == "BOOTX64.EFI" || upName == "BOOTIA32.EFI") &&
            upPath.find("/EFI/") != std::string::npos) {
            if (iso.readAt(static_cast<long>(e.extentLba) * SECTOR, headBuf, headLen)) {
                foundPath = fullPath;
                foundMachine = peMachineFromImage(headBuf, headLen);
                return true;
            }
        }
    }
    for (const auto& e : entries) {
        if (e.isDir && e.name != "." && e.name != "..") {
            if (walkForBootLoader(iso, e.extentLba, e.dataLen, pathPrefix + "/" + e.name,
                                  depth + 1, foundPath, foundMachine, headBuf, headLen)) {
                return true;
            }
        }
    }
    return false;
}

} // namespace

std::string IsoInspection::toJson() const {
    return json::Value(json::Object{
        {"valid_iso", json::Value(validIso)},
        {"bootable", json::Value(bootable)},
        {"bios_bootable", json::Value(biosBootable)},
        {"efi_bootable", json::Value(efiBootable)},
        {"architecture", json::Value(architecture)},
        {"boot_loader", json::Value(bootLoader)},
        {"pe_machine", json::Value(peMachine)},
        {"volume_label", json::Value(volumeLabel)},
        {"size_bytes", json::Value(sizeBytes)},
    }).dump();
}

IsoInspection IsoInspector::inspect(const std::string& path) {
    IsoInspection result;
    File iso(path);
    if (!iso.ok()) return result;

    ::fseek(iso.f, 0, SEEK_END);
    result.sizeBytes = ::ftell(iso.f);

    // --- 1. Primary Volume Descriptor ---------------------------------
    unsigned char pvd[SECTOR];
    if (!iso.readAt(PVD_SECTOR * SECTOR, pvd, SECTOR)) return result;
    if (pvd[0] != 1 || std::memcmp(pvd + 1, "CD001", 5) != 0) return result;
    result.validIso = true;
    {
        // volume label at offset 40, 32 bytes, space padded
        char label[33] = {0};
        std::memcpy(label, pvd + 40, 32);
        std::string l(label);
        while (!l.empty() && l.back() == ' ') l.pop_back();
        result.volumeLabel = l;
    }

    // --- 2. El Torito boot catalog ------------------------------------
    // Scan volume descriptors (starting at sector 16) for the boot record
    // ("EL TORITO SPECIFICATION" at offset 7).
    unsigned char vd[SECTOR];
    for (long sec = PVD_SECTOR; sec < PVD_SECTOR + 32; ++sec) {
        if (!iso.readAt(sec * SECTOR, vd, SECTOR)) break;
        if (vd[0] == 0xFF) break; // volume descriptor set terminator
        if (vd[0] == 0 && std::memcmp(vd + 7, "EL TORITO SPECIFICATION", 23) == 0) {
            uint32_t catalogLba = le32(vd + 0x47);

            unsigned char catalog[SECTOR];
            if (iso.readAt(static_cast<long>(catalogLba) * SECTOR, catalog, SECTOR)) {
                // Catalog: validation entry at offset 0 (platform ID at byte
                // 1), initial/default entry at 32, then optional section
                // headers (0x90/0x91, byte 1 switches the platform) with
                // 0x88 bootable section entries. The initial entry may be
                // 0x00 ("no default image") while bootable SECTIONS still
                // follow — only a 0x00 record PAST the initial entry is the
                // catalog terminator. Media caps come from the catalog: it,
                // not the file tree, is what the firmware actually boots.
                uint8_t platform = catalog[1];
                auto tagEntry = [&](int off) {
                    const uint8_t id = catalog[off];
                    if (id == 0x88) {
                        if (platform == 0x00) result.biosBootable = true;
                        else if (platform == 0xEF) result.efiBootable = true;
                    } else if (id == 0x90 || id == 0x91) {
                        platform = catalog[off + 1];
                    }
                };
                tagEntry(32);
                for (int off = 64; off < SECTOR; off += 32) {
                    if (catalog[off] == 0x00) break; // terminator
                    tagEntry(off);
                }
                result.bootable = result.biosBootable || result.efiBootable;
                if (result.biosBootable && (result.architecture.empty() ||
                                            result.architecture == "unknown")) {
                    // A BIOS boot entry means x86 BIOS-capable media
                    // (overridden later if a loader file says otherwise).
                    result.architecture = "x86";
                }
            }
            break;
        }
    }

    // --- 3. Directory walk for \EFI\BOOT\BOOT*.EFI --------------------
    // Root directory record lives at offset 156 of the PVD (34 bytes).
    const unsigned char* root = pvd + 156;
    uint32_t rootLba = le32(root + 2);
    uint32_t rootLen = le32(root + 10);

    std::vector<unsigned char> head(4096);
    std::string foundPath, foundMachine;
    if (walkForBootLoader(iso, rootLba, rootLen, "", 0, foundPath, foundMachine,
                          head.data(), head.size())) {
        result.bootLoader = foundPath;
        result.peMachine = foundMachine;

        std::string up = upper(foundPath);
        std::string arch;
        if (!foundMachine.empty()) {
            // PE machine type is the authoritative signal.
            if (foundMachine == "AA64") arch = "arm64";
            else if (foundMachine == "8664") arch = "x64";
            else if (foundMachine == "014C") arch = "x86";
        }
        if (arch.empty()) {
            // Fall back to the standardized loader name.
            if (up.find("BOOTAA64.EFI") != std::string::npos) arch = "arm64";
            else if (up.find("BOOTX64.EFI") != std::string::npos) arch = "x64";
            else if (up.find("BOOTIA32.EFI") != std::string::npos) arch = "x86";
        }
        if (!arch.empty()) result.architecture = arch;
        if (result.architecture == "unknown") result.architecture = arch.empty() ? "unknown" : arch;
    }

    // A UEFI-bootable Windows ISO is "bootable" when a loader was found too.
    if (!result.bootLoader.empty()) result.bootable = true;

    return result;
}

} // namespace androwin
