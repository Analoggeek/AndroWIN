#pragma once

// Windows installation-media inspector.
//
// Real ISO 9660 parsing (no external libraries):
//   1. Primary Volume Descriptor at sector 16
//   2. Walk the directory tree for \EFI\BOOT\BOOT{AA64,X64,IA32}.EFI
//   3. Parse the El Torito boot catalog for the bootable flag / platform
//   4. Parse the PE/COFF header of the boot loader for the machine type
//      (0xAA64 ARM64, 0x8664 AMD64, 0x14C i386)
// Name-based and PE-based detection cross-check each other.

#include <string>

namespace androwin {

struct IsoInspection {
    bool validIso = false;       // ISO 9660 PVD found
    bool bootable = false;       // El Torito catalog with a bootable entry
    bool biosBootable = false;   // El Torito x86 BIOS boot entry present
    bool efiBootable = false;    // El Torito UEFI boot entry present
    std::string architecture = "unknown"; // "arm64" | "x64" | "x86" | "unknown"
    std::string bootLoader;      // path of the EFI boot loader if found
    std::string peMachine;       // "AA64" | "8664" | "014C" | ""
    std::string volumeLabel;
    long sizeBytes = 0;

    std::string toJson() const;
};

class IsoInspector {
public:
    // Inspect an ISO file on disk. Never throws; returns an inspection with
    // validIso=false when the file cannot be parsed.
    static IsoInspection inspect(const std::string& path);
};

} // namespace androwin
