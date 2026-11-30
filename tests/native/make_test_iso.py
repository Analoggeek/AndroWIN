#!/usr/bin/env python3
"""Generate minimal synthetic ISO 9660 + El Torito images for AndroWIN tests.

These are NOT Windows images — they only carry the structures the inspector
parses: PVD, El Torito boot record/catalog, and \\EFI\\BOOT\\BOOT*.EFI files
containing a synthetic MZ/PE header with the requested machine type.

Usage: make_test_iso.py <out.iso> <bootloader-name> <machine-hex>
       make_test_iso.py <out.iso> --no-boot-loader
"""
import struct
import sys

SECTOR = 2048


def both_endian32(value: int) -> bytes:
    return struct.pack("<I", value) + struct.pack(">I", value)


def both_endian16(value: int) -> bytes:
    return struct.pack("<H", value) + struct.pack(">H", value)


def directory_record(name: bytes, lba: int, size: int, is_dir: bool) -> bytes:
    name_len = len(name)
    base = 33 + name_len
    pad = 1 if base % 2 == 1 else 0
    rec_len = base + pad
    flags = 0x02 if is_dir else 0x00
    rec = bytearray(rec_len)
    rec[0] = rec_len
    rec[1] = 0
    rec[2:10] = both_endian32(lba)
    rec[10:18] = both_endian32(size)
    rec[25] = flags
    rec[28:32] = both_endian16(1)  # volume sequence number
    rec[32] = name_len
    rec[33:33 + name_len] = name
    return bytes(rec)


def make_pe(machine: int) -> bytes:
    """Synthetic MZ + PE header with the given COFF machine type."""
    pe_offset = 0x40
    img = bytearray(0x200)
    img[0:2] = b"MZ"
    struct.pack_into("<I", img, 0x3C, pe_offset)
    img[pe_offset:pe_offset + 4] = b"PE\x00\x00"
    struct.pack_into("<H", img, pe_offset + 4, machine)
    return bytes(img)


def build_iso(out_path: str, loader_name: str | None, machine: int | None) -> None:
    # Layout (LBAs):
    #   16 PVD | 17 boot record | 18 terminator | 20 boot catalog
    #   30 root dir | 31 EFI dir | 32 BOOT dir | 40 loader image | 41 empty file
    image = bytearray(45 * SECTOR)

    loader_lba, loader_size = 40, SECTOR
    empty_lba, empty_size = 41, SECTOR

    root_entries = bytearray()
    root_entries += directory_record(b"\x00", 30, SECTOR, True)
    root_entries += directory_record(b"\x01", 30, SECTOR, True)
    root_entries += directory_record(b"EFI", 31, SECTOR, True)
    root_entries += directory_record(b"README.TXT;1", empty_lba, empty_size, False)

    efi_entries = bytearray()
    efi_entries += directory_record(b"\x00", 31, SECTOR, True)
    efi_entries += directory_record(b"\x01", 30, SECTOR, True)
    efi_entries += directory_record(b"BOOT", 32, SECTOR, True)

    boot_entries = bytearray()
    boot_entries += directory_record(b"\x00", 32, SECTOR, True)
    boot_entries += directory_record(b"\x01", 31, SECTOR, True)
    if loader_name:
        boot_entries += directory_record(
            loader_name.encode() + b";1", loader_lba, loader_size, False
        )

    def write_sector(lba: int, data: bytes) -> None:
        start = lba * SECTOR
        image[start:start + len(data)] = data

    # --- PVD -----------------------------------------------------------
    pvd = bytearray(SECTOR)
    pvd[0] = 1
    pvd[1:6] = b"CD001"
    pvd[6] = 1
    pvd[40:72] = b"ANDROWIN TEST".ljust(32)
    pvd[80:88] = both_endian32(45)          # volume space size
    pvd[120:124] = both_endian16(1)         # volume set size
    pvd[124:128] = both_endian16(1)         # volume sequence number
    pvd[128:132] = both_endian16(SECTOR)    # logical block size
    pvd[156:190] = directory_record(b"\x00", 30, SECTOR, True)[:34]
    write_sector(16, bytes(pvd))

    # --- El Torito boot record (type 0) --------------------------------
    br = bytearray(SECTOR)
    br[0] = 0
    br[1:6] = b"CD001"
    br[6] = 1
    br[7:30] = b"EL TORITO SPECIFICATION"
    struct.pack_into("<I", br, 0x47, 20)    # boot catalog LBA
    write_sector(17, bytes(br))

    # --- Terminator ----------------------------------------------------
    term = bytearray(SECTOR)
    term[0] = 0xFF
    term[1:6] = b"CD001"
    term[6] = 1
    write_sector(18, bytes(term))

    # --- Boot catalog --------------------------------------------------
    cat = bytearray(SECTOR)
    cat[0] = 0x01                          # validation entry
    cat[1] = 0xEF                          # platform: EFI
    # checksum: sum of all 16-bit words of the entry must be 0
    checksum = 0
    for i in range(0, 30, 2):
        checksum += struct.unpack_from("<H", cat, i)[0]
    struct.pack_into("<H", cat, 0x1C, (-checksum) & 0xFFFF)
    cat[0x1E] = 0x55
    cat[0x1F] = 0xAA
    cat[32] = 0x88                         # initial entry: bootable
    cat[33] = 0x00                         # no emulation
    struct.pack_into("<H", cat, 38, 4)     # sector count
    struct.pack_into("<I", cat, 40, 20)    # load RBA (unused for EFI, kept sane)
    write_sector(20, bytes(cat))

    # --- Directories + payload ----------------------------------------
    write_sector(30, bytes(root_entries))
    write_sector(31, bytes(efi_entries))
    write_sector(32, bytes(boot_entries))
    if loader_name:
        write_sector(loader_lba, make_pe(machine if machine is not None else 0))
    write_sector(empty_lba, b"androwin test payload".ljust(SECTOR))

    with open(out_path, "wb") as f:
        f.write(image)


if __name__ == "__main__":
    args = sys.argv[1:]
    if len(args) == 2 and args[1] == "--no-boot-loader":
        build_iso(args[0], None, None)
    elif len(args) == 3:
        build_iso(args[0], args[1], int(args[2], 16))
    else:
        print(__doc__)
        sys.exit(2)
