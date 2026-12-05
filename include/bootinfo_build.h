#ifndef VMMON_BOOTINFO_BUILD_H
#define VMMON_BOOTINFO_BUILD_H

#include <stddef.h>

#include "bootinfo.h"

/*
 * bootinfo_build.h - build the VMM -> guest handoff structures.
 *
 * Why a separate module: the map is a *policy* decision (which ranges we claim
 * are usable) and it must be unit-testable and printable without a VM. Keeping
 * it out of vm.c means the layout maths has one home, and the log line that the
 * acceptance test asserts on comes from the same place that writes the bytes --
 * they cannot disagree.
 */

struct e820_entry {
	const char *name;   /* for the VMM log only, never written to guest RAM */
	uint64_t base;
	uint64_t len;
	uint32_t type;
};

struct e820_map {
	struct e820_entry entries[BOOTINFO_MAX_ENTRIES];
	unsigned count;
	uint64_t usable_bytes;
};

/*
 * Describe `ram_size` bytes of RAM starting at guest physical 0 using the
 * conventional PC layout: low memory up to 640 KiB, a reserved hole for the VGA
 * and BIOS area, then RAM from 1 MiB upwards.
 */
void e820_build(struct e820_map *map, uint64_t ram_size);

/*
 * Serialise `map` into guest RAM at BOOTINFO_GPA.
 * `guest_ram`/`ram_size` describe the registered region the VMM owns, so the
 * write is bounds-checked against the same memory the guest will read.
 * Returns 0 on success, -1 if the area does not fit in guest RAM.
 */
int e820_write(const struct e820_map *map, void *guest_ram, size_t ram_size);

/* Total bytes the handoff occupies, for logging. */
size_t e820_bytes(const struct e820_map *map);

#endif /* VMMON_BOOTINFO_BUILD_H */
