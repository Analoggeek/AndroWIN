/*
 * tests/acpi_test.c - unit test for devices/acpi.c.
 *
 * A guest payload can prove the firmware ran; it cannot prove the *tables* are
 * right, and the tables are where ACPI is dangerous. Every one of these fields
 * fails silently in a different way:
 *
 *   Bad checksum        a guest prints "invalid checksum" and skips the table,
 *                       so the machine boots with no ACPI and no error that
 *                       points at the table.
 *   Bad Length          OVMF's walker steps into the middle of the next table
 *                       and reads its bytes as a signature.
 *   Missing Local APIC  the OS runs uniprocessor. Not an error, just one CPU.
 *   Wrong DSDT pointer  the device tree is unreadable, the PCI root bridge is
 *                       not declared, and no bus is enumerated.
 *
 * So the checks here are byte-level and structural: the tables are walked the
 * way OVMF walks them (header, Length, next header), the checksums are verified
 * as a guest would, and the contents are read back through the offsets the ACPI
 * spec defines.
 */
#include <stdio.h>
#include <string.h>

#include "acpi.h"

static int checks;
static int failures;

static void check(int cond, const char *what)
{
	checks++;
	if (!cond) {
		failures++;
		printf("FAIL  %s\n", what);
	}
}

static void check_eq(unsigned long got, unsigned long want, const char *what)
{
	checks++;
	if (got != want) {
		failures++;
		printf("FAIL  %s (got 0x%lx, want 0x%lx)\n", what, got, want);
	}
}

static uint32_t rd32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
	       ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t rd64(const uint8_t *p)
{
	return (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4) << 32);
}

/*
 * Walk the blob the way OVMF's AcpiPlatformDxe does: read a header, take its
 * Length, step to the next. Returns the offset of the table with `sig`, or -1.
 */
static int find_table(const uint8_t *blob, int n, const char *sig)
{
	int off = 0;

	while (off + 36 <= n) {
		uint32_t len;

		if (memcmp(blob + off, sig, 4) == 0)
			return off;
		len = rd32(blob + off + 4);
		/*
		 * A zero or absurd length is the failure mode this walker
		 * exists to catch: without the bound check it loops forever or
		 * walks off the end of the buffer.
		 */
		if (len < 36 || off + (int)len > n)
			return -1;
		off += (int)len;
	}
	return -1;
}

/* Every table must sum to zero over its whole Length, checksum byte included. */
static int checksum_ok(const uint8_t *t)
{
	uint32_t len = rd32(t + 4);
	uint8_t sum = 0;
	uint32_t i;

	if (len < 36)
		return 0;
	for (i = 0; i < len; i++)
		sum = (uint8_t)(sum + t[i]);
	return sum == 0;
}

/* An RSDP's first 20 bytes sum to zero; a revision 2 one has a second length. */
static int rsdp_checksums_ok(const uint8_t *r)
{
	uint8_t sum = 0;
	unsigned i;

	for (i = 0; i < 20; i++)
		sum = (uint8_t)(sum + r[i]);
	if (sum != 0)
		return 0;
	if (r[15] < 2)
		return 1;
	sum = 0;
	for (i = 0; i < 36; i++)
		sum = (uint8_t)(sum + r[i]);
	return sum == 0;
}

static uint8_t blob[4096];
static struct acpi_layout layout;

static void build(unsigned ncpu)
{
	int n = acpi_build_tables(blob, sizeof(blob), &layout, ACPI_TABLE_BASE,
				  ncpu);
	check(n > 0, "tables build");
	check_eq((unsigned long)n, layout.length, "returned length matches layout");
}

/* --- the structure OVMF walks ---------------------------------------- */

static void test_headers_valid(void)
{
	static const char *sigs[] = { "DSDT", "FACP", "APIC", "RSDT", "XSDT" };
	int n;
	unsigned i;

	build(4);
	n = (int)layout.length;
	for (i = 0; i < sizeof(sigs) / sizeof(sigs[0]); i++) {
		int off = find_table(blob, n, sigs[i]);

		checks++;
		if (off < 0) {
			failures++;
			printf("FAIL  table %s not found by a header walk\n",
			       sigs[i]);
			continue;
		}
		/* Length must be at least the header, and the checksum must
		 * cover exactly Length bytes. */
		checks++;
		if (!checksum_ok(blob + off)) {
			failures++;
			printf("FAIL  %s checksum does not sum to zero\n",
			       sigs[i]);
		}
	}

	/* The walk must consume the blob exactly: a gap means a Length is
	 * short, an overrun means one is long. */
	{
		int off = 0, walked = 0;

		while (off + 36 <= n) {
			uint32_t len = rd32(blob + off + 4);

			if (len < 36 || off + (int)len > n)
				break;
			off += (int)len;
			walked++;
		}
		check_eq((unsigned long)off, (unsigned long)n,
			 "walk consumes the blob exactly, no gap or overlap");
		check_eq((unsigned long)walked, 5UL, "five tables in the blob");
	}
}

static void test_layout_pointers(void)
{
	int n = (int)layout.length;
	int off;

	build(4);

	/* Each recorded address must actually be where that table sits. */
	off = find_table(blob, n, "DSDT");
	check_eq(layout.dsdt_addr, ACPI_TABLE_BASE, "DSDT is at the base");
	check_eq((unsigned long)off, 0, "DSDT is first in the blob");

	off = find_table(blob, n, "FACP");
	check_eq(layout.fadt_addr, ACPI_TABLE_BASE + (unsigned)off,
		 "FADT layout address matches its offset");

	off = find_table(blob, n, "APIC");
	check_eq(layout.madt_addr, ACPI_TABLE_BASE + (unsigned)off,
		 "MADT layout address matches its offset");

	off = find_table(blob, n, "RSDT");
	check_eq(layout.rsdt_addr, ACPI_TABLE_BASE + (unsigned)off,
		 "RSDT layout address matches its offset");

	off = find_table(blob, n, "XSDT");
	check_eq(layout.xsdt_addr, ACPI_TABLE_BASE + (unsigned)off,
		 "XSDT layout address matches its offset");
}

/* --- FADT ------------------------------------------------------------ */

static void test_fadt(void)
{
	int n;
	int off;
	const uint8_t *f;

	build(4);
	n = (int)layout.length;
	off = find_table(blob, n, "FACP");
	if (off < 0) {
		check(0, "FADT present");
		return;
	}
	f = blob + off;

	/* Revision 2 is 244 bytes; a guest reads X_DSDT at 140 only when the
	 * length says the field is there. */
	check_eq(rd32(f + 4), 244, "FADT length is the ACPI 2.0 size");
	check_eq(f[8], 2, "FADT revision is 2");

	/* Both DSDT pointers must name the same table: a guest on an ACPI 1.0
	 * path reads the 32-bit one at 36, a 2.0 guest reads 140. */
	check_eq(rd32(f + 36), layout.dsdt_addr, "FADT DSDT pointer");
	check_eq((unsigned long)rd64(f + 140), (unsigned long)layout.dsdt_addr,
		 "FADT X_DSDT pointer");

	/* No PM timer advertised: a guest polls the address, and a block that
	 * is described but not backed is a hang in acpi_pm_read. */
	check_eq(rd32(f + 76), 0, "FADT PM_TMR_BLK is absent, not bogus");

	/* IOAPIC-capable: without this a guest does not use the APIC for IRQ
	 * routing and falls back to the 8259 pair alone. */
	check_eq(rd32(f + 112) & 0x20, 0x20,
		 "FADT flags say the 8259s can be replaced by the APIC");
}

/* --- MADT: the CPU count, which is the acceptance criterion ---------- */

static unsigned madt_count_cpus(const uint8_t *m, uint32_t len)
{
	unsigned off = 44;
	unsigned cpus = 0;

	while (off + 2 <= len) {
		uint8_t type = m[off];
		uint8_t elen = m[off + 1];

		if (elen < 2 || off + elen > len)
			break;
		if (type == 0)
			cpus++;
		off += elen;
	}
	return cpus;
}

static void test_madt_cpu_count(void)
{
	static const unsigned counts[] = { 1, 2, 4, 8, 16, 32 };
	unsigned i;

	for (i = 0; i < sizeof(counts) / sizeof(counts[0]); i++) {
		unsigned want = counts[i];
		int n;
		int off;
		uint32_t mlen;
		char what[96];

		build(want);
		n = (int)layout.length;
		off = find_table(blob, n, "APIC");
		if (off < 0) {
			check(0, "MADT present");
			continue;
		}
		mlen = rd32(blob + off + 4);

		snprintf(what, sizeof(what),
			 "MADT describes %u Local APIC entries for ncpu=%u", want,
			 want);
		check_eq(madt_count_cpus(blob + off, mlen), want, what);

		/* The length has to cover every entry: an OS reads
		 * entries until Length is exhausted, so a short length hides
		 * the CPUs past the cut. */
		snprintf(what, sizeof(what),
			 "MADT length %u covers %u CPUs plus IOAPIC and override",
			 mlen, want);
		check_eq(mlen, 44 + want * 8 + 12 + 10, what);
	}
}

static void test_madt_contents(void)
{
	int n;
	int off;
	const uint8_t *m;
	uint32_t mlen;
	unsigned o;
	unsigned cpus = 0, ioapics = 0, overrides = 0, enabled = 0;
	unsigned i;

	build(4);
	n = (int)layout.length;
	off = find_table(blob, n, "APIC");
	if (off < 0) {
		check(0, "MADT present");
		return;
	}
	m = blob + off;
	mlen = rd32(m + 4);

	/* The Local APIC has to be where the VMM's in-kernel irqchip put it, or
	 * the guest programs an address nothing answers. */
	check_eq(rd32(m + 36), 0xFEE00000, "MADT Local APIC base");
	check_eq(rd32(m + 40) & 1, 1, "MADT PCAT_COMPAT: dual 8259 present");

	for (o = 44; o + 2 <= mlen; ) {
		uint8_t type = m[o];
		uint8_t elen = m[o + 1];

		if (elen < 2 || o + elen > mlen)
			break;
		if (type == 0) {
			/* UID and APIC ID must agree, and bit 0 must be set:
			 * an entry that is not flagged enabled describes a
			 * CPU the OS will not schedule on. */
			check_eq(m[o + 2], m[o + 3],
				 "Local APIC UID equals its APIC ID");
			if (rd32(m + o + 4) & 1)
				enabled++;
			cpus++;
		} else if (type == 1) {
			ioapics++;
			check_eq(rd32(m + o + 4), 0xFEC00000,
				 "I/O APIC base");
			check_eq(rd32(m + o + 8), 0, "I/O APIC GSI base");
		} else if (type == 2) {
			overrides++;
			/* IRQ 0 -> GSI 2 is what makes the 8254 fire on a
			 * PC. Without it a guest programs GSI 0 and the timer
			 * never ticks. */
			check_eq(m[o + 3], 0, "override source is IRQ 0");
			check_eq(rd32(m + o + 4), 2, "IRQ 0 is routed to GSI 2");
		}
		o += elen;
	}

	check_eq(cpus, 4, "four Local APIC entries");
	check_eq(enabled, 4, "all four CPUs are enabled");
	check_eq(ioapics, 1, "exactly one I/O APIC");
	check_eq(overrides, 1, "exactly one IRQ override");

	/* APIC IDs must be distinct: two CPUs sharing one is a machine that
	 * describes four processors and can only ever wake one. */
	{
		unsigned seen[32] = { 0 };
		int dup = 0;

		for (i = 0; i < 4; i++) {
			uint8_t id = m[44 + i * 8 + 3];

			if (id < 32) {
				if (seen[id])
					dup = 1;
				seen[id] = 1;
			}
		}
		check(!dup, "Local APIC IDs are distinct");
	}
}

/* --- DSDT: the AML has to parse -------------------------------==----- */

/*
 * Walk the AML the way a parser does: ScopeOp takes its name *before* the
 * package length, which is the one opcode laid out that way, and DeviceOp then
 * holds a 4-character name and a run of Name objects.
 */
static void test_dsdt_aml(void)
{
	int n;
	int off;
	const uint8_t *d;
	uint32_t len;
	unsigned o;

	build(1);
	n = (int)layout.length;
	off = find_table(blob, n, "DSDT");
	if (off < 0) {
		check(0, "DSDT present");
		return;
	}
	d = blob + off;
	len = rd32(d + 4);

	o = 36;
	check_eq(d[o], 0x10, "DSDT starts with ScopeOp");
	o++;
	check_eq(d[o], 0x5C, "Scope is rooted at \\");
	o++;
	check_eq(d[o], 0x2E, "Scope name uses DualNamePrefix");
	o++;
	check(memcmp(d + o, "_SB_", 4) == 0, "Scope name is _SB_");
	o += 4;

	/*
	 * PkgLength counts from its own first byte to the end of the package.
	 * `o` is the offset of that byte, so the package ends at o + plen --
	 * measuring after incrementing lands one byte past the end.
	 */
	{
		uint8_t plen = d[o];

		check_eq((unsigned long)(o + plen), (unsigned long)len,
			 "Scope PkgLength ends exactly at the table end");
		o++;
	}

	check_eq(d[o], 0x5B, "device begins with ExtOpPrefix");
	o++;
	check_eq(d[o], 0x82, "device is DeviceOp");
	o++;

	/* Multi-byte PkgLength: lead byte 0xC0|n, then n count bytes. */
	{
		uint8_t lead = d[o];
		unsigned nbytes = lead & 0x0F;
		uint32_t body = 0;
		unsigned i;

		unsigned lead_at = o;

		check_eq(lead & 0xC0, 0xC0, "device PkgLength is multi-byte");
		o++;
		for (i = 0; i < nbytes; i++)
			body |= (uint32_t)d[o + i] << (8 * i);
		o += nbytes;
		/* The package starts at the lead byte, so it ends at
		 * lead_at + body -- not at o + body. */
		check_eq((unsigned long)lead_at + body, (unsigned long)len,
			 "device PkgLength ends at the table end");
	}

	check(memcmp(d + o, "PCI0", 4) == 0, "device is named PCI0");
	o += 4;

	/* Name (_HID, EisaId ("PNP0A03")) -- the PCI root bridge. The EisaId
	 * is byte-swapped on the wire, so the value read back is 0x030AD041. */
	check_eq(d[o], 0x08, "first object is NameOp");
	o++;
	check(memcmp(d + o, "_HID", 4) == 0, "object is _HID");
	o += 4;
	check_eq(d[o], 0x0C, "_HID value is a DWord");
	o++;
	check_eq(rd32(d + o), 0x030AD041,
		 "_HID is PNP0A03, the PCI root bridge");
	o += 4;

	check_eq(d[o], 0x08, "second object is NameOp");
	o++;
	check(memcmp(d + o, "_UID", 4) == 0, "object is _UID");
	o += 4;
	check_eq(d[o], 0x00, "_UID is 0");
	o++;

	check_eq(d[o], 0x08, "third object is NameOp");
	o++;
	check(memcmp(d + o, "_ADR", 4) == 0, "object is _ADR");
	o += 4;
	check_eq(d[o], 0x00, "_ADR is 0");

	/* Nothing but zeros after the last object: a parser that walks past
	 * the device finds 0x00, which is not a valid opcode, and stops. */
	o++;
	while (o < len && d[o] == 0)
		o++;
	check_eq((unsigned long)o, (unsigned long)len,
		 "no stray bytes after the AML body");
}

/* --- RSDT / XSDT ----------------------------------------------------- */

static void test_pointer_arrays(void)
{
	int n;
	int roff, xoff;
	unsigned i;

	build(8);
	n = (int)layout.length;
	roff = find_table(blob, n, "RSDT");
	xoff = find_table(blob, n, "XSDT");
	if (roff < 0 || xoff < 0) {
		check(0, "RSDT and XSDT present");
		return;
	}

	check_eq((rd32(blob + roff + 4) - 36) / 4, 3, "RSDT has three entries");
	check_eq((rd32(blob + xoff + 4) - 36) / 8, 3, "XSDT has three entries");

	/* Both must name the same three tables. An OS on the 32-bit path uses
	 * the RSDT, so pointing only the XSDT correctly gives a machine with no
	 * ACPI to an older guest. */
	for (i = 0; i < 3; i++) {
		uint32_t r = rd32(blob + roff + 36 + i * 4);
		uint64_t x = rd64(blob + xoff + 36 + i * 8);

		check_eq((unsigned long)x, (unsigned long)r,
			 "RSDT and XSDT agree on each address");
	}

	/* And each address must be a table that is actually in the blob. */
	for (i = 0; i < 3; i++) {
		uint64_t a = rd64(blob + xoff + 36 + i * 8);
		int at = (int)(a - ACPI_TABLE_BASE);
		char what[64];

		snprintf(what, sizeof(what),
			 "XSDT entry %u points inside the blob", i);
		check(at >= 0 && at + 36 <= n, what);
		if (at >= 0 && at + 36 <= n) {
			uint32_t tlen = rd32(blob + at + 4);

			snprintf(what, sizeof(what),
				 "XSDT entry %u names a table with a valid length",
				 i);
			check(tlen >= 36 && at + (int)tlen <= n, what);
		}
	}
}

/* --- the RSDP -------------------------------------------------------- */

static void test_rsdp(void)
{
	uint8_t rsdp[36];
	uint8_t big[4096];
	struct acpi_layout info;
	int n;
	int i;

	n = acpi_build_tables(big, sizeof(big), &info, ACPI_TABLE_BASE, 2);
	check(n > 0, "tables build for the RSDP test");

	/* The RSDP comes from the same builder via the fw_cfg path; reproduce
	 * its two addresses here and check the structure it must carry. */
	memset(rsdp, 0, sizeof(rsdp));
	{
		/*
		 * Built through the public entry point that fw_cfg uses, so
		 * this is the same bytes OVMF installs rather than a
		 * second implementation that could drift.
		 */
		acpi_build_rsdp_for_test(rsdp, info.rsdt_addr, info.xsdt_addr);
	}

	check(memcmp(rsdp, "RSD PTR ", 8) == 0, "RSDP has the scan signature");
	check_eq(rsdp[15], 2, "RSDP revision 2, so an XSDT is present");
	check_eq(rd32(rsdp + 20), 36, "RSDP length is the revision 2 size");
	check_eq(rd32(rsdp + 16), info.rsdt_addr, "RSDP RSDT address");
	check_eq((unsigned long)rd64(rsdp + 24), (unsigned long)info.xsdt_addr,
		 "RSDP XSDT address");

	/*
	 * Both checksums: the first 20 bytes are what an ACPI 1.0 guest
	 * checks before it believes the pointer, the whole 36 what a 2.0 guest
	 * checks before it believes the length. Getting only the first right
	 * gives a table that is found and then discarded.
	 */
	{
		uint8_t sum = 0;

		for (i = 0; i < 20; i++)
			sum = (uint8_t)(sum + rsdp[i]);
		check_eq(sum, 0, "RSDP first checksum covers the first 20 bytes");
	}
	check(rsdp_checksums_ok(rsdp), "RSDP extended checksum covers all 36");
}

/* --- the RAM placement --------------------------------------------- */

static void test_placed_in_ram(void)
{
	/*
	 * A buffer standing in for guest RAM, zeroed the way a fresh VM's RAM
	 * is. The RSDP carries a guest-physical address, so the tables have to
	 * be at that address or the pointer names zeros.
	 */
	static uint8_t ram[2 * 1024 * 1024];
	int off;

	memset(ram, 0, sizeof(ram));
	check_eq(acpi_place_in_ram(ram, sizeof(ram), 4), 0,
		 "tables placed in simulated RAM");

	off = find_table(ram + ACPI_TABLE_BASE, 4096, "RSDT");
	check(off >= 0, "a table walk at the base finds the tables");

	/* And the same walk must find nothing at the RSDP's alternative home,
	 * which proves the placement address is the one that was used. */
	check_eq(find_table(ram, 4096, "RSDT"), -1,
		 "nothing was placed at address zero");

	/*
	 * Too small a RAM must be refused rather than written past the end.
	 *
	 * The refusal logs an error on stderr -- correct for a real VMM, and
	 * this test does not try to suppress it. run_tests.sh reads only stdout
	 * for the summary line so the expected error does not look like noise.
	 */
	check_eq(acpi_place_in_ram(ram, 1024, 4), (unsigned long)-1,
		 "placement fails when RAM is smaller than the table window");
}

int main(void)
{
	test_headers_valid();
	test_layout_pointers();
	test_fadt();
	test_madt_cpu_count();
	test_madt_contents();
	test_dsdt_aml();
	test_pointer_arrays();
	test_rsdp();
	test_placed_in_ram();

	if (failures != 0) {
		printf("acpi_test: %d of %d checks FAILED\n", failures, checks);
		return 1;
	}
	printf("acpi_test: all %d checks passed\n", checks);
	return 0;
}
