/*
 * devices/fwcfg_files.c - the *contents* of the fw_cfg files OVMF reads.
 *
 * fwcfg.c is the transport: ports, selector, cursor, byte order. This file is
 * the payload, and it is separate because the two change for different reasons.
 * The transport is QEMU's protocol and frozen; the tables below are a picture of
 * *this machine*, and they will keep changing as the VMM grows devices.
 *
 * The tables are built from the same numbers the VMM gives the guest elsewhere,
 * which is the point: fw_cfg's memory map and the VMM's own idea of its RAM must
 * not be able to disagree, because the disagreement is invisible until a boot
 * hangs somewhere unrelated.
 */
#include <stdlib.h>
#include <string.h>

#include "acpi.h"
#include "fwcfg.h"
#include "log.h"

/* QEMU's E820_ENTRY: two 64-bit fields then a 32-bit type, packed. OVMF's
 * EFI_E820_ENTRY64 is the same layout. All fields are big-endian on the wire. */
#define E820_MAX_ENTRIES 8

struct e820_entry {
	uint64_t base;
	uint64_t length;
	uint32_t type;
};

#define E820_TYPE_MEMORY 1
#define E820_TYPE_RESERVED 2

static void put_be32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v >> 24);
	p[1] = (uint8_t)(v >> 16);
	p[2] = (uint8_t)(v >> 8);
	p[3] = (uint8_t)v;
}

static size_t encode_e820(uint8_t *out, size_t cap,
			  const struct e820_entry *e, unsigned n)
{
	size_t need = (size_t)n * 20;
	unsigned i;
	size_t off = 0;

	if (cap < need)
		return 0;
	for (i = 0; i < n; i++) {
		/* base and length are 64-bit, and a 32-bit VMM would still
		 * have to emit them whole: OVMF reads 20-byte entries and will
		 * misparse a short one as the next entry's start. */
		put_be32(out + off + 0, (uint32_t)(e[i].base >> 32));
		put_be32(out + off + 4, (uint32_t)e[i].base);
		put_be32(out + off + 8, (uint32_t)(e[i].length >> 32));
		put_be32(out + off + 12, (uint32_t)e[i].length);
		put_be32(out + off + 16, e[i].type);
		off += 20;
	}
	return off;
}

/*
 * etc/e820: what RAM exists, plus the reserved windows a firmware must not
 * treat as free. This is the single most important file here -- PlatformScanE820
 * is how OVMF's PEI phase learns the size of memory, and a map that says "all
 * RAM ends at 1 MiB" produces a firmware that boots into a tiny bubble of memory
 * and faults when it tries to grow.
 */
static int build_e820(struct fwcfg_dev *d)
{
	struct e820_entry e[E820_MAX_ENTRIES];
	unsigned n = 0;
	uint8_t buf[E820_MAX_ENTRIES * 20];
	size_t len;
	uint64_t ram = d->ram_size;

	memset(e, 0, sizeof(e));
	/* Conventional low memory. Below 1 MiB is real-mode territory and is
	 * reported as usable in the 640 KiB part only, exactly as a PC BIOS
	 * would: the 0xA0000-0x100000 window is VGA and BIOS ROM space and
	 * claiming it as RAM is how a firmware ends up placing a stack on top
	 * of a device. */
	e[n].base = 0x00000000;
	e[n].length = 0x0009FC00;   /* 639 KiB, up to 0xA0000 */
	e[n].type = E820_TYPE_MEMORY;
	n++;
	e[n].base = 0x000A0000;
	e[n].length = 0x00060000;   /* 0xA0000..0x100000 */
	e[n].type = E820_TYPE_RESERVED;
	n++;

	/* RAM above 1 MiB. The VMM maps RAM as one contiguous region from 0, so
	 * everything up to ram_size that is not the reserved hole is usable. */
	if (ram > 0x100000) {
		e[n].base = 0x00100000;
		e[n].length = ram - 0x100000;
		e[n].type = E820_TYPE_MEMORY;
		n++;
	}

	/* The firmware's own flash at the top of 4 GiB. Reported as reserved,
	 * not as memory: it is read-only where it matters, and a guest that
	 * treats it as RAM will try to write its stack there. OVMF relocates the
	 * flash but still expects the region it was mapped at to be described
	 * honestly. */
	e[n].base = 0xFFC00000ULL;
	e[n].length = 0x00400000ULL;
	e[n].type = E820_TYPE_RESERVED;
	n++;

	len = encode_e820(buf, sizeof(buf), e, n);
	if (len == 0) {
		log_error("fw_cfg: e820 table does not fit");
		return -1;
	}
	if (fwcfg_set_file(d, "etc/e820", buf, (uint32_t)len) < 0)
		return -1;
	log_info("fw_cfg: etc/e820: %u entries, RAM %llu MiB", n,
		 (unsigned long long)(ram >> 20));
	return 0;
}

/*
 * etc/reserved-memory-end: the first address above which RAM is available for
 * allocation after the firmware's own reserved structures. Zero means "work it
 * out from the e820 map", which is what every non-hypervisor-firmware boot does;
 * only QEMU's memory hotplug path ever sets a real value here.
 */
static int build_reserved_end(struct fwcfg_dev *d)
{
	uint8_t buf[8] = { 0, 0, 0, 0, 0, 0, 0, 0 };

	if (fwcfg_set_file(d, "etc/reserved-memory-end", buf, sizeof(buf)) < 0)
		return -1;
	return 0;
}

int fwcfg_add_default_files(struct fwcfg_dev *d)
{
	if (d == NULL)
		return -1;
	if (build_e820(d) < 0)
		return -1;
	if (build_reserved_end(d) < 0)
		return -1;
	/*
	 * ACPI tables. Registered here rather than by the caller so that every
	 * firmware boot has them, and so that the CPU count in the MADT and the
	 * one in FW_CFG_NB_CPUS come from the same field.
	 *
	 * A failure is logged and survived: a firmware boot without ACPI tables
	 * is the behaviour this VMM had before them -- OVMF installs its own
	 * minimal set and a single-processor machine boots. Refusing to start
	 * would turn a degraded machine into no machine.
	 */
	if (acpi_add_fwcfg_files(d, d->cpu_count) < 0)
		log_warn("fw_cfg: no ACPI tables, the firmware will install its "
			 "own and the guest will see one processor");

	/* Deliberately absent: etc/smbios/smbios-tables. A stub table is worse
	 * than no table -- OVMF installs the SMBIOS protocol from whatever is
	 * there, so a malformed entry-on-board record is installed at face
	 * value and then walked by every OS that boots afterwards. An absent
	 * file means "this machine has none", and the boot continues. */
	return 0;
}
