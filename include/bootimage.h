#ifndef VMMON_BOOTIMAGE_H
#define VMMON_BOOTIMAGE_H

#include <stddef.h>
#include <stdint.h>

/*
 * bootimage.h - the VMM as a boot loader.
 *
 * WHY THIS EXISTS
 *   Milestones 1-5 loaded a flat binary at 0x7C00 and ran it. That is enough to
 *   test mode switches, but a boot loader is a different job: the image on disk
 *   has an MBR (512 bytes ending in the 0xAA55 signature) and a payload that is
 *   *not* at 0x7C00. The VMM now stages the whole image in RAM, enters the MBR
 *   at 0x7C00 exactly like a BIOS, and lets the MBR jump to the payload.
 *
 * TWO THINGS THE VMM DOES, AND WHY
 *   1. It places the image at BOOT_IMAGE_GPA (1 MiB) and describes that window in
 *      the boot-info header. There is no disk controller yet (virtio-blk is a
 *      later milestone), so this is how the payload gets reachable. It is the
 *      same trick a firmware uses for its own reserved regions: real RAM, but
 *      advertised as reserved until the boot image is no longer needed.
 *   2. It enters the MBR with 0xAA55 in AX and the image GPA in EBX, following
 *      the EDD/INT13 convention. A boot sector that sees the signature it was
 *      loaded by can tell it was booted correctly instead of from garbage.
 *
 * WHAT IT DELIBERATELY DOES NOT DO
 *   It does not parse a partition table, run boot code, or understand a file
 *   system. The MBR is executed under KVM like any other guest code; the VMM
 *   only checks the signature, because a corrupt image should fail with a clear
 *   error instead of a triple fault from random bytes.
 */

/* Why the image was rejected, for the error message. */
enum bootimage_status {
	BOOTIMAGE_OK = 0,
	BOOTIMAGE_TOO_SHORT,   /* smaller than one sector                    */
	BOOTIMAGE_TOO_BIG,     /* larger than the reserved window            */
	BOOTIMAGE_NO_SIGNATURE /* bytes 510..511 are not 0x55 0xAA          */
};

/*
 * Validate an image that is about to be booted from. `len` is the file length.
 * Returns BOOTIMAGE_OK or the reason it is unusable. Never modifies `image`.
 */
enum bootimage_status bootimage_check(const void *image, size_t len);

/* Human-readable text for a status, for logs. Never NULL. */
const char *bootimage_status_name(enum bootimage_status st);

/* Last sector number covered by an image of `len` bytes: len/512, rounded up,
 * minus one. 0 for an empty image. Lets the log say "sectors 0..1". */
unsigned bootimage_last_sector(size_t len);

#endif /* VMMON_BOOTIMAGE_H */
