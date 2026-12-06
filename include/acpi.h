#ifndef VMMON_ACPI_H
#define VMMON_ACPI_H

#include <stddef.h>
#include <stdint.h>

struct fwcfg_dev;

/*
 * acpi.h - the ACPI tables an OS finds its machine described in.
 *
 * See devices/acpi.c for how these reach the guest and why OVMF does not
 * strictly need them. The short version: OVMF falls back to its own minimal
 * tables when fw_cfg carries none, and those tables describe a single-processor
 * machine. Generating them here is what makes the guest's CPU count agree with
 * the number of vCPUs this VMM actually offers.
 */

/*
 * Where the tables are placed in guest-physical memory.
 *
 * 0xE0000 is the standard home: it is inside the 0xE0000-0xFFFFF ROM window
 * that an OS scans for the RSDP signature, and it is in the region the e820 map
 * already marks reserved, so nothing else gets allocated on top of it. Placing
 * the RSDP in ordinary RAM works until the guest's allocator hands that page to
 * a driver and scribbles over the only pointer to the whole machine description.
 */
#define ACPI_TABLE_BASE 0x000E0000ULL

/*
 * Where the RSDP goes. It has to be inside the same 0xE0000-0xFFFFF window an
 * OS scans, on a 16-byte boundary, and clear of the tables themselves. 0xF0000
 * satisfies all three for any CPU count up to ACPI_MAX_CPUS.
 *
 * This is the pointer an OS actually uses. The tables being somewhere in RAM is
 * no good on its own -- an OS finds them by scanning for this structure, not by
 * knowing where a VMM decided to put them.
 */
#define ACPI_RSDP_BASE 0x000F0000ULL

/*
 * Enough for the tables with room to spare; the local APIC entry is 8 bytes, so
 * a 32-CPU machine costs 256 bytes more than a 1-CPU one.
 */
#define ACPI_MADT_MAX_LEN 512

/*
 * An upper bound on processors described. Not a hardware limit -- it is what
 * fits in ACPI_MADT_MAX_LEN alongside the I/O APIC and override entries, and
 * exceeding it would silently truncate the MADT's entry list while claiming a
 * longer length.
 */
#define ACPI_MAX_CPUS 32

/*
 * Where acpi_build_tables() put each table, so the caller can place the same
 * bytes at the same guest-physical addresses. The pointers inside FADT, RSDT
 * and XSDT are absolute guest addresses, so the buffer has to land exactly
 * where these say or the whole structure points at the wrong memory.
 */
struct acpi_layout {
	uint32_t dsdt_addr;
	uint32_t fadt_addr;
	uint32_t madt_addr;
	uint32_t rsdt_addr;
	uint32_t xsdt_addr;
	uint32_t length;        /* total bytes of the concatenated blob */
};

/*
 * Build the tables end to end into `out`, as "etc/acpi/tables" wants them.
 * `base` is the guest-physical address the buffer will be placed at. Returns
 * the number of bytes written, or -1 if they do not fit.
 */
int acpi_build_tables(uint8_t *out, size_t cap, struct acpi_layout *info,
		      uint64_t base, unsigned ncpu);

/*
 * Build the tables and register them with fw_cfg as "etc/acpi/tables" and
 * "etc/acpi/rsdp". Must be called before the vCPU runs.
 *
 * `ncpu` must be the same number FW_CFG_NB_CPUS reports. A guest that is told
 * four CPUs by fw_cfg and finds one Local APIC entry in the MADT will use one
 * -- and the disagreement shows up much later as a scheduler that counts
 * processors and then has nowhere to put them.
 */
int acpi_add_fwcfg_files(struct fwcfg_dev *d, unsigned ncpu);

/*
 * Copy the tables to ACPI_TABLE_BASE in guest RAM.
 *
 * The pointers inside FADT, RSDT and XSDT are absolute guest addresses, so the
 * bytes have to exist at exactly the addresses acpi_build_tables() recorded.
 * Writing them to fw_cfg alone is not enough and is worse than useless: OVMF
 * would install an RSDP that points at guest memory containing whatever was
 * there before -- usually zeros, which is a table with signature 0x00000000.
 *
 * `ram` is the host pointer to guest-physical zero, `ram_size` its length.
 * Returns 0, or -1 if the window does not fit in RAM.
 */
int acpi_place_in_ram(void *ram, size_t ram_size, unsigned ncpu);

/*
 * Build the 36-byte RSDP into `out`. Exposed so the unit test can verify the
 * doubly-checksummed structure OVMF installs rather than reimplementing it and
 * testing the copy.
 */
uint32_t acpi_build_rsdp_for_test(uint8_t *out, uint32_t rsdt, uint64_t xsdt);

#endif /* VMMON_ACPI_H */
