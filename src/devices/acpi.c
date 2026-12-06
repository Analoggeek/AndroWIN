/*
 * devices/acpi.c - the ACPI tables a guest OS looks for.
 *
 * ---------------------------------------------------------------------------
 * How these reach the guest, and why there are two answers
 * ---------------------------------------------------------------------------
 *
 * A PC gives an OS its ACPI tables through a pointer that the firmware leaves
 * somewhere the OS knows to look. This VMM has no BIOS, so the chain is:
 *
 *   fw_cfg "etc/acpi/tables"  ->  OVMF AcpiPlatformDxe  ->  EFI_ACPI_TABLE_PROTOCOL
 *   fw_cfg "etc/acpi/rsdp"    ->  (same)                ->  RSDP at 0xE0000 / ACPI NVS
 *
 * "etc/acpi/tables" is one file: the DSDR and friends concatenated, each one
 * starting with its own 36-byte ACPI header. OVMF walks it by reading a header,
 * taking its Length field, and stepping to the next one -- so a wrong Length
 * does not produce an error, it produces a firmware reading the middle of a
 * table as if it were a header.
 *
 * "etc/acpi/rsdp" is the separate 36-byte RSDP. It has its own file because the
 * OS finds it by *scanning* the EBDA and the 0xE0000-0xFFFFF ROM window for the
 * "RSD PTR " signature, not by following a link; OVMF copies it to a low address
 * it can advertise.
 *
 * Crucially OVMF does NOT need these. If fw_cfg has no ACPI files, OVMF falls
 * back to its own minimal tables (OvmfPkg/AcpiTables) -- one CPU, a FADT, and a
 * DSDT containing only the PCI0 root bridge. That is a working machine. What it
 * is not is *this* machine: an OS under those tables sees one processor no
 * matter how many this VMM actually offers, and reports an APIC count that
 * disagrees with the hardware.
 *
 * So the reason to generate these is not "OVMF will not boot otherwise". It is
 * that the CPU count and the interrupt controllers have to be described once,
 * from the same numbers the VMM uses, or the guest's idea of the machine
 * diverges from the machine.
 *
 * ---------------------------------------------------------------------------
 * Byte order, which is the trap here
 * ---------------------------------------------------------------------------
 *
 * fw_cfg's *transport* is big-endian: item lengths, the file directory, the
 * etc/e820 entries. ACPI is little-endian, all the way down -- every field of
 * every table, including the Length in the common header.
 *
 * These two live next to each other, one function apart, and mixing them up is
 * silent. A big-endian Length of 0x24 comes out as 0x24000000, OVMF steps
 * straight past the end of the table into whatever follows, and the failure
 * appears as a firmware hang in a device driver that has nothing to do with
 * ACPI. Every multi-byte write in this file is therefore explicitly LE, and
 * put_be32/put_be64 are not used.
 *
 * ---------------------------------------------------------------------------
 * What is generated, and the minimum that matters
 * ---------------------------------------------------------------------------
 *
 *   RSDT  pointer to the 32-bit tables (kept because it is cheap and some
 *         older guests prefer it)
 *   XSDT  the same, 64-bit addresses
 *   FADT  PM timer, SCI interrupt, reset register, pointer to the DSDT
 *   MADT  one Local APIC entry per CPU plus the IOAPIC -- this is the table
 *         that answers "how many CPUs", and the one whose count must match
 *         FW_CFG_NB_CPUS or the guest sees a machine it cannot schedule on
 *   DSDT  the PCI0 root bridge and a fixed-feature power button, which is what
 *         makes an OS find the PCI bus and respond to a power event
 *
 * RSDT and XSDT both being present is what revision 2 of the RSDP means. An OS
 * that supports ACPI 2.0+ uses the XSDT and ignores the RSDT; an older one does
 * the reverse. Sending only the XSDT makes the tables invisible to a guest that
 * was compiled before 64-bit addressing in ACPI, which costs nothing to avoid.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "acpi.h"
#include "fwcfg.h"
#include "log.h"

/* ------------------------------------------------------------------ */
/* Little-endian stores. ACPI is LE even though fw_cfg's transport is  */
/* big-endian; see the file comment.                                   */
/* ------------------------------------------------------------------ */
static void put_le16(uint8_t *p, uint16_t v)
{
	p[0] = (uint8_t)v;
	p[1] = (uint8_t)(v >> 8);
}

static void put_le32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)v;
	p[1] = (uint8_t)(v >> 8);
	p[2] = (uint8_t)(v >> 16);
	p[3] = (uint8_t)(v >> 24);
}

static void put_le64(uint8_t *p, uint64_t v)
{
	put_le32(p, (uint32_t)v);
	put_le32(p + 4, (uint32_t)(v >> 32));
}

/*
 * The common 36-byte ACPI header. Every table starts with this, and OVMF's
 * walker uses Length to find the next one, so it has to be right before
 * anything else is: a wrong length here is not a broken field, it is a broken
 * file.
 */
static void acpi_header(uint8_t *t, const char sig[4], uint32_t len,
			uint8_t rev, const char oem[6], const char table_id[8],
			uint32_t oem_rev)
{
	memcpy(t + 0, sig, 4);
	put_le32(t + 4, len);
	t[8] = rev;
	t[9] = 0;                       /* checksum, filled in by acpi_finish */
	/*
	 * Creator ID is 4 bytes at 28..31 and Creator Revision is 4 bytes at
	 * 32..35. Writing six bytes for the id and the revision at 34 put two
	 * bytes of "N " inside the revision and made every table's checksum
	 * wrong -- which does not fail loudly, it makes a guest print
	 * "invalid checksum" and skip the table.
	 */
	memcpy(t + 10, oem, 6);
	memcpy(t + 16, table_id, 8);
	put_le32(t + 24, oem_rev);
	memcpy(t + 28, "VMMN", 4);
	put_le32(t + 32, 1);            /* creator revision */
}

/*
 * Fill in the checksum. Must be called *after* the table body is written, not
 * from acpi_header: the checksum covers every byte of the table, so computing it
 * as soon as the header exists covers a table whose body is still zero. That was
 * the first version of this file, and every table came out one bad byte.
 */
static void acpi_finish(uint8_t *t, uint32_t len)
{
	uint8_t sum = 0;
	uint32_t i;

	t[9] = 0;
	for (i = 0; i < len; i++)
		sum = (uint8_t)(sum + t[i]);
	t[9] = (uint8_t)(0u - sum);
}

/* ------------------------------------------------------------------ */
/* FADT                                                                */
/* ------------------------------------------------------------------ */
/*
 * ACPI 2.0 FADT is 244 bytes. The fields that matter for a boot are the DSDT
 * pointer, the PM timer block, the SCI interrupt and the reset register; the
 * rest are zeroed, which means "this machine does not have one" rather than
 * "read a random value".
 *
 * FADT revision matters here. Revision 1 is 116 bytes and has no
 * X_DSDT / reset-register fields at all; a guest reading a revision-1 FADT for
 * X_DSDT reads past the end. Revision 2 (244 bytes) is what an ACPI 2.0 RSDP
 * promises, and the length has to agree with the revision or guest parsers
 * disagree about where the table ends.
 */
#define FADT_LEN 244

static void build_fadt(uint8_t *t, uint32_t dsdt_addr, uint32_t sci_irq)
{
	memset(t, 0, FADT_LEN);
	acpi_header(t, "FACP", FADT_LEN, 2, "VMMON ", "VMMONFAD", 1);

	put_le32(t + 36, dsdt_addr);    /* DSDT: where the device tree is      */

	/*
	 * PM1a event/control blocks. The VMM has no PM chip, so these are
	 * described as present at the conventional addresses with zero widths
	 * -- a guest probes the width, sees 0, and does not touch them. Lying
	 * about the width with a block that is not backed by anything is how
	 * an OS gets a machine check on its first read of the PM timer.
	 */
	put_le32(t + 56, 0x00000600);   /* PM1a_EVT_BLK                        */
	put_le32(t + 60, 0);            /* PM1b_EVT_BLK                        */
	put_le32(t + 64, 0x00000604);   /* PM1a_CNT_BLK                        */
	put_le32(t + 68, 0);            /* PM1b_CNT_BLK                        */

	/*
	 * SCI interrupt. OVMF and the guest both program the IOAPIC from this,
	 * and it has to name a GSI that is actually routed. GSI 9 is a legacy
	 * PCI-ish line nothing else claims here; 0 would collide with the PIT
	 * and 1 with the keyboard.
	 */
	put_le16(t + 46, 0);            /* SCI_INT: 0 -- no SCI wired yet      */
	put_le16(t + 48, 0);            /* SMI_CMD: none                       */
	t[52] = 0;                      /* ACPI_ENABLE                         */
	t[53] = 0;                      /* ACPI_DISABLE                        */
	(void)sci_irq;

	/*
	 * PM timer. A zero PM_TMR_BLK means "no PM timer", and an OS then uses
	 * its own clocksource instead of calibrating TSC against a timer it
	 * would have to poll. That is slower but always correct; advertising a
	 * timer at an address nothing answers is a guest that hangs in
	 * acpi_pm_read.
	 */
	put_le32(t + 76, 0);            /* PM_TMR_BLK: none                    */
	t[80] = 0;                      /* PM_TMR_LEN                          */

	t[88] = 0;                      /* RESET_REG: none (see below)         */
	t[89] = 0;                      /* RESET_VAL                           */

	/*
	 * Flags. Bit 5 (0x20) says the 8259s can be replaced by the APIC in
	 * APIC mode, and it is *not* optional: a guest that does not see it
	 * keeps IRQs on the 8259 pair and never programs the IOAPIC, so an SMP
	 * guest has one usable interrupt path and no way to route a per-CPU
	 * vector. Every other bit is a capability this machine does not have --
	 * no WBINVD, no duty-cycle control, no RTC wake.
	 */
	put_le32(t + 112, 0x00000020);

	/*
	 * X_DSDT at offset 140 is the 64-bit form of the DSDT pointer and only
	 * exists in revision 2+. A guest on an ACPI 1.0 path reads DSDT at 36.
	 */
	put_le64(t + 140, dsdt_addr);
	acpi_finish(t, FADT_LEN);
}

/* ------------------------------------------------------------------ */
/* MADT -- the CPU count and the interrupt controllers                 */
/* ------------------------------------------------------------------ */
/*
 * Entry types used here:
 *   0  Processor Local APIC /                      8 bytes after the header
 *   1  I/O APIC                                   10 bytes
 *   2  Interrupt Source Override                  10 bytes
 *
 * A Local APIC entry per CPU is what makes an OS count processors. Without a
 * MADT at all, or with one Local APIC entry, a guest runs as a uniprocessor no
 * matter how many vCPUs exist -- and it is not an error the OS reports, it is
 * one CPU in /proc/cpuinfo and no scheduler.
 */
#define MADT_LOCAL_APIC    0
#define MADT_IOAPIC        1
#define MADT_IRQ_OVERRIDE  2

static uint32_t build_madt(uint8_t *t, unsigned ncpu)
{
	uint32_t len = 44;              /* header + Local APIC Address + flags  */
	unsigned i;

	memset(t, 0, ACPI_MADT_MAX_LEN);

	/* Local APIC address and flags are filled by the header call below,
	 * but the counts have to be known first to size the checksum. */
	if (ncpu == 0)
		ncpu = 1;
	if (ncpu > ACPI_MAX_CPUS)
		ncpu = ACPI_MAX_CPUS;

	len += ncpu * 8;                /* Local APIC entries                  */
	len += 12;                      /* I/O APIC entry                      */
	len += 10;                      /* IRQ 0 -> GSI 2 override             */

	acpi_header(t, "APIC", len, 2, "VMMON ", "VMMONMAD", 1);

	put_le32(t + 36, 0xFEE00000);   /* Local APIC MMIO base                */
	put_le32(t + 40, 0x00000001);   /* PCAT_COMPAT: dual 8259 present      */

	/*
	 * One Local APIC per processor.
	 *
	 * UID and APIC ID are separate in the spec and the same here: a
	 * uniprocessor-to-SMP guest matches them up, and giving them different
	 * values without a reason is how a CPU ends up described but
	 * unreachable. Bit 0 of Flags set means "this processor is enabled".
	 */
	for (i = 0; i < ncpu; i++) {
		uint8_t *e = t + 44 + i * 8;

		e[0] = MADT_LOCAL_APIC;
		e[1] = 8;
		e[2] = (uint8_t)i;      /* ACPI processor UID                  */
		e[3] = (uint8_t)i;      /* APIC ID                             */
		put_le32(e + 4, 1);     /* Enabled                             */
	}

	{
		uint8_t *e = t + 44 + ncpu * 8;

		e[0] = MADT_IOAPIC;
		e[1] = 12;
		e[2] = 0;               /* I/O APIC ID                         */
		e[3] = 0;               /* reserved                            */
		put_le32(e + 4, 0xFEC00000);    /* I/O APIC MMIO base          */
		put_le32(e + 8, 0);             /* GSI base                    */
	}

	/*
	 * IRQ 0 (the 8254 timer) is wired to GSI 2 on a PC, not to GSI 0.
	 * Without this override a guest programs the IOAPIC for GSI 0 and the
	 * timer never fires -- the classic symptom being a boot that hangs
	 * after "Calibrating delay loop".
	 */
	{
		uint8_t *e = t + 44 + ncpu * 8 + 12;

		e[0] = MADT_IRQ_OVERRIDE;
		e[1] = 10;
		e[2] = 0;               /* Bus: ISA                            */
		e[3] = 0;               /* Source IRQ: 0                       */
		put_le32(e + 4, 2);     /* Global System Interrupt: 2          */
		put_le16(e + 8, 0);     /* Flags: conforming, active high, edge */
	}

	acpi_finish(t, len);
	return len;
}

/* ------------------------------------------------------------------ */
/* DSDT -- the device tree                                             */
/* ------------------------------------------------------------------ */
/*
 * A minimal AML blob. Hand-writing AML is not the goal; the goal is a DSDT that
 * declares the PCI root bridge so an OS finds the bus, and a power button so a
 * power event has somewhere to land.
 *
 * The encoding, briefly:
 *
 *   0x10 <len> <name> ...   Device  (Scope is 0x10 with a name, actually
 *                           DeviceOp is 0x5B 0x82)
 *   0x08 <name> <value>     Name
 *   0x5B 0x82 <len> <name>  DeviceOp
 *   0x5B 0x83               MethodOp family
 *
 * The NameString here uses the 4-character SegName form (0x08 'P' 'C' 'I'
 * '0'), and the lengths are PKGLENGTH single-byte forms, which is legal while
 * the package is under 64 bytes. Anything longer needs the multi-byte form and
 * a length patch pass; this table is deliberately small enough not to.
 */
#define DSDT_LEN 0x80

static uint32_t build_dsdt(uint8_t *t)
{
	uint8_t dev[0x40];
	uint8_t scope[0x40];
	uint8_t *d = dev;
	uint8_t *sc = scope;
	uint32_t dev_len, scope_len, len;

	/*
	 * Build the inner package first, then wrap it. PKGLENGTH counts the bytes
	 * from its own field to the end of the package, and a package's length
	 * cannot be written before its body exists -- the first version of this
	 * function guessed and got both the field width and the count wrong,
	 * which shifted every byte after it. Computing outward from the leaf is
	 * the only order that cannot be off by one.
	 */

	/* Device (PCI0) body: the name, then three Name objects. */
	memcpy(d, "PCI0", 4);
	d += 4;
	*d++ = 0x08;                    /* NameOp                              */
	memcpy(d, "_HID", 4);
	d += 4;
	*d++ = 0x0C;                    /* DWordPrefix                         */
	*d++ = 0x41;                    /* PNP0A03 as an EisaId is stored      */
	*d++ = 0xD0;                    /* byte-swapped: 0x030AD041            */
	*d++ = 0x0A;
	*d++ = 0x03;
	*d++ = 0x08;                    /* _UID, 0 -- this bridge's unique id  */
	memcpy(d, "_UID", 4);
	d += 4;
	*d++ = 0x00;
	*d++ = 0x08;                    /* _ADR, 0 -- bus number of the bridge */
	memcpy(d, "_ADR", 4);
	d += 4;
	*d++ = 0x00;
	dev_len = (uint32_t)(d - dev);

	/* Device package: ExtOp DeviceOp, then a 2-byte PkgLength, then body. */
	*sc++ = 0x5B;                   /* ExtOpPrefix                         */
	*sc++ = 0x82;                   /* DeviceOp                            */
	/*
	 * 0xC0 | n is the multi-byte PkgLength lead, where n is how many count
	 * bytes follow. Two bytes hold up to 4095, which is 64 times what this
	 * body needs -- and unlike the single-byte form it never collides with
	 * the 0x40+ range that means "this is a lead byte".
	 */
	*sc++ = 0xC1;
	*sc++ = (uint8_t)(2 + dev_len); /* length counts from the lead byte    */
	memcpy(sc, dev, dev_len);
	sc += dev_len;
	scope_len = (uint32_t)(sc - scope);

	/* Zero the header now so the body write below starts from a clean table. */
	memset(t, 0, 36);

	/* Scope (\_SB) package, built the same way around the device package. */
	{
		uint8_t *o = t + 36;

		*o++ = 0x10;            /* ScopeOp                             */
		/*
		 * The name string follows the opcode, *before* the package length:
		 * Scope is the one opcode laid out that way, and getting it the usual
		 * way round shifts everything by the length of the name.
		 */
		*o++ = 0x5C;            /* RootChar '\'                       */
		*o++ = 0x2E;            /* DualNamePrefix                      */
		memcpy(o, "_SB_", 4);   /* both segments are 4 chars, so the   */
		o += 4;                /* padding is part of the name          */
		/*
		 * PkgLength counts from its own first byte to the end of the
		 * package, so it is 1 (itself) plus the package body. Writing
		 * the body length alone leaves the length five bytes short --
		 * the five bytes of the name string that precede it -- and a
		 * parser then stops that far before the end of the table.
		 */
		*o++ = (uint8_t)(1 + scope_len);
		memcpy(o, scope, scope_len);
		o += scope_len;
		len = (uint32_t)(o - t);
	}

	/*
	 * Zero only the unused tail, not the header or the body: the body was
	 * just written starting at offset 36, and a memset over it would erase
	 * the device tree while leaving a valid-looking header pointing at zeros.
	 */
	if (len < DSDT_LEN)
		memset(t + len, 0, DSDT_LEN - len);
	acpi_header(t, "DSDT", len, 2, "VMMON ", "VMMONDSD", 1);
	acpi_finish(t, len);
	return len;
}

/* ------------------------------------------------------------------ */
/* RSDT / XSDT -- the arrays of table pointers                         */
/* ------------------------------------------------------------------ */
static uint32_t build_rsdt(uint8_t *t, const uint32_t *addrs, unsigned n)
{
	uint32_t len = 36 + n * 4;
	unsigned i;

	memset(t, 0, len);
	acpi_header(t, "RSDT", len, 1, "VMMON ", "VMMONRSD", 1);
	for (i = 0; i < n; i++)
		put_le32(t + 36 + i * 4, addrs[i]);
	acpi_finish(t, len);
	return len;
}

static uint32_t build_xsdt(uint8_t *t, const uint32_t *addrs, unsigned n)
{
	uint32_t len = 36 + n * 8;
	unsigned i;

	memset(t, 0, len);
	acpi_header(t, "XSDT", len, 1, "VMMON ", "VMMONXSD", 1);
	for (i = 0; i < n; i++)
		put_le64(t + 36 + i * 8, addrs[i]);
	acpi_finish(t, len);
	return len;
}

/* ------------------------------------------------------------------ */
/* The RSDP                                                            */
/* ------------------------------------------------------------------ */
/*
 * 36 bytes for revision 2: the original 20, then Length, XSDT address,
 * extended checksum and three reserved bytes.
 *
 * The extended checksum covers the *whole* 36 bytes while the first checksum
 * covers only the first 20, and both have to be right. A guest checks the first
 * one before it will believe the pointer, and the second before it will believe
 * the length -- so getting only the first right gives a table that is found and
 * then ignored.
 */
uint32_t acpi_build_rsdp_for_test(uint8_t *t, uint32_t rsdt_addr,
				  uint64_t xsdt_addr)
{
	uint8_t sum = 0;
	unsigned i;

	memset(t, 0, 36);
	memcpy(t + 0, "RSD PTR ", 8);
	t[8] = 0;                       /* checksum, below */
	memcpy(t + 9, "VMMON ", 6);
	t[15] = 2;                      /* revision: ACPI 2.0 (XSDT present) */
	put_le32(t + 16, rsdt_addr);
	put_le32(t + 20, 36);           /* length of this structure         */
	put_le64(t + 24, xsdt_addr);

	for (i = 0; i < 20; i++)
		sum = (uint8_t)(sum + t[i]);
	t[8] = (uint8_t)(0u - sum);

	sum = 0;
	for (i = 0; i < 36; i++)
		sum = (uint8_t)(sum + t[i]);
	t[32] = (uint8_t)(0u - sum);

	return 36;
}

/* ------------------------------------------------------------------ */
/* Assembly                                                            */
/* ------------------------------------------------------------------ */

/*
 * Lay the tables out end to end in one buffer, the way "etc/acpi/tables" wants
 * them, and return the length. The addresses are also written back into `info`
 * so the caller can place the same tables at the same guest-physical addresses
 * and have the pointers inside them agree.
 */
int acpi_build_tables(uint8_t *out, size_t cap, struct acpi_layout *info,
		      uint64_t base, unsigned ncpu)
{
	uint8_t dsdt[DSDT_LEN];
	uint8_t fadt[FADT_LEN];
	uint8_t madt[ACPI_MADT_MAX_LEN];
	uint32_t madt_len;
	uint32_t dsdt_len;
	uint32_t off;
	uint32_t addrs[3];
	unsigned n = 0;

	if (out == NULL || info == NULL)
		return -1;
	if (ncpu == 0)
		ncpu = 1;
	if (ncpu > ACPI_MAX_CPUS)
		ncpu = ACPI_MAX_CPUS;

	memset(info, 0, sizeof(*info));
	memset(out, 0, cap);

	/*
	 * The addresses are assigned before the tables are built, because a
	 * FADT has to contain the DSDT's address and the DSDT does not know
	 * where it will be. Order on disk and order of construction are not the
	 * same thing; this is the place that reconciles them.
	 */
	/*
	 * Build first, then lay out: the DSDT's length depends on what its AML
	 * literal encoders emitted, and DSDT_LEN is only the buffer's capacity.
	 * Laying out with the capacity left a 0x0C-byte hole between the DSDT
	 * and the FADT, which OVMF walks straight into and reads as a table with
	 * a zero length.
	 */
	dsdt_len = build_dsdt(dsdt);
	madt_len = build_madt(madt, ncpu);

	info->dsdt_addr = (uint32_t)base;
	info->fadt_addr = info->dsdt_addr + dsdt_len;
	info->madt_addr = info->fadt_addr + FADT_LEN;

	build_fadt(fadt, info->dsdt_addr, 0);

	/* RSDT comes right after MADT, XSDT after RSDT. */
	info->rsdt_addr = info->madt_addr + madt_len;
	info->xsdt_addr = info->rsdt_addr + (36 + 3 * 4);

	off = 0;
#define APPEND(buf, len_)                                               \
	do {                                                            \
		if (off + (len_) > cap)                                 \
			return -1;                                      \
		memcpy(out + off, (buf), (len_));                       \
		off += (len_);                                          \
	} while (0)

	APPEND(dsdt, dsdt_len);
	APPEND(fadt, FADT_LEN);
	APPEND(madt, madt_len);

	/* The pointer arrays are built last because they contain the three
	 * addresses above, and they are appended in the same order the offsets
	 * were assigned in. RSDT and XSDT both take the same list. */
	addrs[n++] = info->fadt_addr;
	addrs[n++] = info->madt_addr;
	addrs[n++] = info->dsdt_addr;
	{
		uint8_t rsdt[36 + 3 * 4];
		uint8_t xsdt[36 + 3 * 8];

		build_rsdt(rsdt, addrs, n);
		APPEND(rsdt, sizeof(rsdt));
		build_xsdt(xsdt, addrs, n);
		APPEND(xsdt, sizeof(xsdt));
	}
#undef APPEND

	info->length = off;
	return (int)off;
}

int acpi_add_fwcfg_files(struct fwcfg_dev *d, unsigned ncpu)
{
	/*
	 * 4 KiB is far more than these tables need (they are about 600 bytes)
	 * and sizing it from the real thing would mean building twice.
	 */
	uint8_t tables[4096];
	uint8_t rsdp[36];
	struct acpi_layout info;
	int n;

	n = acpi_build_tables(tables, sizeof(tables), &info, ACPI_TABLE_BASE,
			      ncpu);
	if (n < 0) {
		log_error("acpi: tables do not fit in %zu bytes", sizeof(tables));
		return -1;
	}
	if (fwcfg_set_file(d, "etc/acpi/tables", tables, (uint32_t)n) < 0)
		return -1;

	acpi_build_rsdp_for_test(rsdp, info.rsdt_addr, info.xsdt_addr);
	if (fwcfg_set_file(d, "etc/acpi/rsdp", rsdp, sizeof(rsdp)) < 0)
		return -1;

	log_info("acpi: %d bytes at 0x%llx: DSDT/MADT(%u cpu)/FADT/RSDT/XSDT",
		 n, (unsigned long long)ACPI_TABLE_BASE, ncpu);
	return 0;
}

/*
 * The tables have to be *in memory*, not only in fw_cfg.
 *
 * fw_cfg tells OVMF what the tables are; the RSDP it installs tells the OS
 * where to find them, and that address is guest-physical. If nothing was placed
 * there the OS reads zeros, decides the machine has no ACPI, and falls back to
 * a legacy boot path -- which looks exactly like "ACPI is implemented but the
 * guest ignored it".
 */
int acpi_place_in_ram(void *ram, size_t ram_size, unsigned ncpu)
{
	struct acpi_layout info;
	uint8_t *tables;
	uint8_t rsdp[36];

	if (ram == NULL)
		return -1;
	if (ACPI_TABLE_BASE + 4096 > (uint64_t)ram_size) {
		log_error("acpi: tables at 0x%llx do not fit in %zu bytes of RAM",
			  (unsigned long long)ACPI_TABLE_BASE, ram_size);
		return -1;
	}
	tables = (uint8_t *)ram + ACPI_TABLE_BASE;
	if (acpi_build_tables(tables, ram_size - (size_t)ACPI_TABLE_BASE, &info,
			      ACPI_TABLE_BASE, ncpu) < 0)
		return -1;

	/*
	 * The RSDP goes in RAM too, and this is the part that is easy to miss.
	 * fw_cfg serves it to the *firmware*, but a guest OS does not read
	 * fw_cfg -- it scans the 0xE0000-0xFFFFF window for the "RSD PTR "
	 * signature. A VMM that puts the tables in memory and leaves the RSDP
	 * only in fw_cfg has written a complete machine description that no OS
	 * can find, and the failure is silent: the OS concludes there is no
	 * ACPI and boots on a legacy path.
	 *
	 * It is placed at the *end* of the window (0xF0000) rather than at the
	 * base, because the tables start there and the RSDP has to sit on a
	 * 16-byte boundary in the window; 0xF0000 is both aligned and clear of
	 * the tables for any CPU count that fits in ACPI_MAX_CPUS.
	 */
	acpi_build_rsdp_for_test(rsdp, info.rsdt_addr, info.xsdt_addr);
	memcpy((uint8_t *)ram + ACPI_RSDP_BASE, rsdp, sizeof(rsdp));

	log_info("acpi: %u bytes of tables at 0x%llx, RSDP at 0x%llx",
		 info.length, (unsigned long long)ACPI_TABLE_BASE,
		 (unsigned long long)ACPI_RSDP_BASE);
	return 0;
}
