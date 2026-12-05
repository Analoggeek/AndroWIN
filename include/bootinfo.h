#ifndef VMMON_BOOTINFO_H
#define VMMON_BOOTINFO_H

#include <stdint.h>

/*
 * bootinfo.h - the VMM -> guest handoff area.
 *
 * WHY THIS EXISTS
 *   A VMM cannot just drop a kernel into memory and jump: the guest has no way
 *   to discover how much RAM exists, where it lives, or which ranges are holes.
 *   Every real boot protocol solves this (multiboot, E820, UEFI memory map).
 *   We use the E820 shape because (a) it is the smallest useful format, (b) it
 *   is what bootloaders already emit, and (c) a future kernel stage can consume
 *   it unchanged.
 *
 * WHY A FIXED PHYSICAL ADDRESS
 *   The guest is entered with no argument registers it can trust (real mode ->
 *   protected mode -> long mode, each stage rewrites registers), so the
 *   handoff is by convention at a known address, exactly like the real-mode
 *   boot protocol at 0x90000. 0x5000 is inside low memory, below our image at
 *   0x7C00, so the guest can never overwrite it by loading itself.
 *
 * LAYOUT (all little-endian, packed, no padding surprises):
 *
 *   0x5000  u32  entry_count
 *   0x5004  u32  version            (currently 1)
 *   0x5008  u64  boot_image_gpa
 *   0x5010  u32  boot_image_bytes   (0 when no image was supplied)
 *   0x5014  u32  boot_image_sectors
 *   0x5018  entry[0]
 *           entry[]: u64 base, u64 len, u32 type, u32 acpi_extended
 *
 *   entry size is 24 bytes; `type` follows the E820 convention:
 *   1 = usable RAM, 2 = reserved (VGA/BIOS holes, MMIO), 3 = ACPI reclaimable,
 *   4 = ACPI NVS, 5 = bad memory.
 *
 * DELIBERATE SIMPLIFICATION (documented, not hidden)
 *   Our RAM region is physically contiguous 0..2 MiB, but we advertise the
 *   classic PC layout with the 0xA0000..0xFFFFF hole marked reserved. That is
 *   what a kernel expects, and marking the hole usable would teach the guest a
 *   lie it would later crash on. The cost is that we currently waste the use of
 *   384 KiB we do have mapped; that is the right trade for compatibility.
 */

#define BOOTINFO_GPA        0x00005000u
#define BOOTINFO_VERSION    1u
#define BOOTINFO_MAX_ENTRIES 16u

#define BOOTINFO_ENTRY_SIZE 24u
#define BOOTINFO_HEADER_SIZE 24u /* entries start at 0x5018 */

/*
 * THE BOOT IMAGE, and why it is described three ways
 *
 *   The disk image the guest is booted from contains a 512-byte MBR (loaded by
 *   the VMM at 0x7C00, as a BIOS would) followed by a flat payload. The MBR
 *   cannot read a disk -- we have no disk controller yet -- so the VMM also
 *   places the whole image in a reserved window of guest RAM. That window is a
 *   convention, exactly like the map itself:
 *
 *     BOOT_IMAGE_GPA   where the image starts in guest RAM
 *     BOOT_IMAGE_MAX   how much room the guest may read
 *     BOOTINFO_GPA     where this header lives
 *
 *   is not described here a second time in a different layout; the guest reads
 *   the two GPAs from the header:
 *
 *     0x5008  u64  boot_image_gpa
 *     0x5010  u32  boot_image_bytes
 *     0x5014  u32  boot_image_sectors
 *
 *   WHY NOT JUST USE THE E820 MAP: the map describes *memory*, not boot
 *   artefacts. Encoding "the disk is at 0x100000" as an E820 entry would tell a
 *   kernel it has less usable RAM than it does, permanently. Loading the image
 *   into the top MiB and marking that reserved for the boot duration is the
 *   honest description, and it is what a real firmware does with its own
 *   reserved regions.
 */
#define BOOT_IMAGE_GPA   0x00100000u  /* 1 MiB: above the E820 span we test */
#define BOOT_IMAGE_MAX   (1024u * 1024u)
#define BOOT_SECTOR_SIZE 512u
#define MBR_SIZE         512u

/* E820 region types */
#define E820_USABLE     1u
#define E820_RESERVED   2u
#define E820_ACPI_RECL  3u
#define E820_ACPI_NVS   4u
#define E820_BAD        5u

#endif /* VMMON_BOOTINFO_H */
