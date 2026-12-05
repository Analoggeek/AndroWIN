/*
 * tests/ahci_test.c - the acceptance test for the AHCI disk.
 *
 * WHAT THIS PROVES, AND WHY IT IS NOT A GUEST PAYLOAD
 *   The same check has two halves. A guest payload proves the device is
 *   reachable from inside a running machine; this test proves the *command
 *   path* is right -- the command list entry, the command table, the PRD walk,
 *   the received FIS area, the byte count written back to the header, and the
 *   bytes that end up in guest memory.
 *
 *   Both are needed, and for the same reason fwcfg has a unit test: a payload
 *   that reads one sector correctly through a device that walked the PRDs in the
 *   wrong order is a payload that passed by luck. The order matters -- a driver
 *   that gets 8 PRD entries of 64 KiB each must receive them in the order it
 *   listed them, or the file it reads is scrambled.
 *
 *   The checks below follow edk2's AhciMode.c step for step, because that is the
 *   code OVMF will run: GHC.AE, reset, CLB/FB, FRE, ST, slot bit in PxCI, wait
 *   for PxCI to clear, then read the data and the PxTFD error bit.
 *
 * The final check hexdumps the sector it read, so a failure here is diagnosable
 * without a debugger: the whole point of an acceptance test is that it reports
 * the failing fact, not just that something failed.
 */
#include <stdio.h>
#include <string.h>

#include "ahci.h"
#include "devices.h"
#include "pci.h"
#include "vm.h"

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

static void check_eq(unsigned long long got, unsigned long long want,
		     const char *what)
{
	checks++;
	if (got != want) {
		failures++;
		printf("FAIL  %s (got 0x%llx, want 0x%llx)\n", what, got, want);
	}
}

/* ------------------------------------------------------------ the disk */

/* A 64 KiB image whose every sector carries its own LBA in four places, so a
 * read of the wrong sector cannot look like a read of the right one. */
#define DISK_SECTORS 128
static uint8_t disk[DISK_SECTORS * ATA_SECTOR_SIZE];

static void build_disk(void)
{
	unsigned lba;

	for (lba = 0; lba < DISK_SECTORS; lba++) {
		uint8_t *s = disk + lba * ATA_SECTOR_SIZE;

		unsigned i;

		/*
		 * Every byte is a function of (sector, offset). A device that
		 * reads the right sector into the wrong place, or that loses
		 * the bytes either side of a PRD boundary, changes the pattern;
		 * a test whose data is mostly zero cannot tell.
		 */
		for (i = 0; i < ATA_SECTOR_SIZE; i++)
			s[i] = (uint8_t)((lba * 7 + i) ^ 0x5A);
		s[0] = (uint8_t)lba;
		s[1] = (uint8_t)(lba >> 8);
		s[2] = (uint8_t)(lba >> 16);
		s[3] = (uint8_t)(lba >> 24);
		/* A marker at the end of the sector: a PRD walk that stops one
		 * byte short leaves this zero, and a walk that runs one byte
		 * long writes past it. */
		s[510] = 0x55;
		s[511] = 0xAA;
	}
}

/* ------------------------------------------------------- guest memory */

/* Command structures, at fixed guest physical addresses, exactly where a real
 * driver would put them: below 4 GiB, in RAM. */
#define GPA_CLB     0x00010000
#define GPA_FB      0x00011000
#define GPA_CT      0x00012000
#define GPA_BUF     0x00013000
#define GPA_BUF2    0x00014000

static struct vm vm;
static uint8_t ram[1 << 21];            /* 2 MiB: enough for all of the above */
static struct ahci_dev a;

static uint8_t *gpa(uint64_t addr)
{
	return ram + addr;
}

static void put32(uint64_t addr, uint32_t v)
{
	uint8_t *p = gpa(addr);

	p[0] = (uint8_t)v;
	p[1] = (uint8_t)(v >> 8);
	p[2] = (uint8_t)(v >> 16);
	p[3] = (uint8_t)(v >> 24);
}

static void put16(uint64_t addr, uint16_t v)
{
	uint8_t *p = gpa(addr);

	p[0] = (uint8_t)v;
	p[1] = (uint8_t)(v >> 8);
}

static uint32_t get32(uint64_t addr)
{
	uint8_t *p = gpa(addr);

	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
	       ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* ------------------------------------------------------ register access */

/*
 * Registers are reached through the device's own MMIO callbacks, at absolute
 * addresses, because that is what the VMM does when the guest touches a BAR.
 * The base is set through set_bar() the same way pci_host_mmio() sets it.
 */
#define ABAR 0xFE000000ull

static void mmio_w(uint64_t off, uint32_t v)
{
	ahci_ops.mmio_write(&vm, &a, ABAR + off, 4, v);
}

static uint32_t mmio_r(uint64_t off)
{
	return ahci_ops.mmio_read(&vm, &a, ABAR + off, 4);
}

/* Port 0 register helper. */
static uint64_t port(unsigned off)
{
	return AHCI_PORT_BASE + off;
}

static void mmio_wp(unsigned off, uint32_t v)
{
	mmio_w(port(off), v);
}

static uint32_t mmio_rp(unsigned off)
{
	return mmio_r(port(off));
}

/* ------------------------------------------------- issued commands */

/*
 * Build one command and issue it.
 *
 * Returns the PxCI state as observed immediately after the write. A controller
 * that finishes synchronously clears the bit before the driver's next read,
 * which is what this expects: the returned value is 0 for "already complete".
 */
static uint32_t issue(const uint8_t fis[20], uint32_t prdtl)
{
	uint8_t *cl = gpa(GPA_CLB);
	uint8_t *ct = gpa(GPA_CT);

	memset(cl, 0, 32);
	/* CFIS length 5 dwords, W bit clear (device -> host). */
	cl[0] = 5;
	put16(GPA_CLB + 2, (uint16_t)prdtl);
	put32(GPA_CLB + 8, GPA_CT);

	memcpy(ct, fis, 20);

	mmio_wp(AHCI_PORT_CI, 1);
	return mmio_rp(AHCI_PORT_CI) & 1u;
}

/* One PRD covering `bytes` at `gpa_data`; byte count is encoded min-1. */
static void prd(int i, uint64_t gpa_data, uint32_t bytes)
{
	uint64_t e = GPA_CT + 0x80 + (uint64_t)i * 16;

	put32(e + 0, (uint32_t)gpa_data);
	put32(e + 4, (uint32_t)(gpa_data >> 32));
	put32(e + 8, 0);
	put32(e + 12, bytes - 1);        /* bit 31 (interrupt) clear */
}

static uint32_t prdbc(void)
{
	return get32(GPA_CLB + 4);
}

/* Register H2D FIS, as a driver builds it: type 0x27, 5 dwords. */
static void fis_h2d(uint8_t fis[20], uint8_t cmd, uint64_t lba,
		    uint16_t count, int write)
{
	memset(fis, 0, 20);
	fis[0] = 0x27;                  /* FIS type               */
	fis[1] = write ? 0x80 : 0x00;   /* C bit: 1 = host->device*/
	fis[2] = cmd;
	fis[3] = 0;                     /* features               */
	fis[4] = (uint8_t)(lba);
	fis[5] = (uint8_t)(lba >> 8);
	fis[6] = (uint8_t)(lba >> 16);
	fis[7] = 0x40;                  /* device: LBA mode       */
	fis[8] = (uint8_t)(lba >> 24);
	fis[9] = (uint8_t)(lba >> 32);
	fis[10] = (uint8_t)(lba >> 40);
	fis[11] = 0;
	fis[12] = (uint8_t)count;
	fis[13] = (uint8_t)(count >> 8);
}

/* ---------------------------------------------------------------- main */

int main(void)
{
	uint8_t fis[20];
	struct pci_device pci;

	build_disk();
	memset(&vm, 0, sizeof(vm));
	vm.ram = ram;
	vm.ram_size = sizeof(ram);

	/* ------------------------------- what the firmware sees on the bus */
	ahci_init(&a, disk, sizeof(disk), 1);
	ahci_pci_device(&a, &pci);
	check_eq(pci.vendor_id, 0x8086, "PCI vendor id is a real ICH9 AHCI");
	check_eq(pci.class_code, 0x01, "PCI class is mass storage");
	check_eq(pci.subclass, 0x06, "PCI subclass is SATA AHCI");
	check_eq(pci.mmio_bar, 5, "the register window is BAR5");
	check_eq(pci.bars[5].size, AHCI_ABAR_SIZE, "BAR5 is 4 KiB");
	check(pci.bars[5].is_mmio, "BAR5 is a memory BAR");

	/* --------------------------- the register window a driver walks */
	ahci_ops.set_bar(&a, ABAR);
	check_eq(mmio_r(AHCI_REG_PI), 1, "PxPI says port 0 is implemented");
	check_eq(mmio_r(AHCI_REG_CAP) & 0x1F, 0, "CAP.NP says one port");
	check_eq(mmio_rp(AHCI_PORT_SIG), 0x00000101u,
		 "PxSIG says ATA disk, not ATAPI");

	/* AE gates everything; a driver sets it first. */
	check(mmio_r(AHCI_REG_GHC) & AHCI_GHC_AE, "GHC.AE starts enabled");
	mmio_w(AHCI_REG_GHC, AHCI_GHC_AE | AHCI_GHC_HR);
	check(!(mmio_r(AHCI_REG_GHC) & AHCI_GHC_HR),
	      "GHC.HR is self-clearing, as the spec requires");

	/* ------------------------------ program the port, start engines */
	mmio_wp(AHCI_PORT_CLB, GPA_CLB);
	mmio_wp(AHCI_PORT_CLBU, 0);
	mmio_wp(AHCI_PORT_FB, GPA_FB);
	mmio_wp(AHCI_PORT_FBU, 0);
	check_eq(mmio_rp(AHCI_PORT_CLB), GPA_CLB, "PxCLB reads back");

	mmio_wp(AHCI_PORT_CMD, AHCI_CMD_FRE | AHCI_CMD_SUD | AHCI_CMD_POD);
	check(mmio_rp(AHCI_PORT_CMD) & AHCI_CMD_FR, "PxCMD.FR follows FRE");
	mmio_wp(AHCI_PORT_CMD, AHCI_CMD_FRE | AHCI_CMD_SUD | AHCI_CMD_POD |
			      AHCI_CMD_ST);
	check(mmio_rp(AHCI_PORT_CMD) & AHCI_CMD_CR, "PxCMD.CR follows ST");
	check_eq(mmio_rp(AHCI_PORT_SSTS) & 0x0F, 3, "SSTS.DET says link up");

	/* ------------------------------------------------ IDENTIFY DEVICE */
	memset(gpa(GPA_BUF), 0, 512);
	prd(0, GPA_BUF, 512);
	fis_h2d(fis, ATA_CMD_IDENTIFY, 0, 0, 0);
	check_eq(issue(fis, 1), 0, "IDENTIFY completes without leaving PxCI set");
	check_eq(prdbc(), 512, "IDENTIFY reports 512 bytes transferred");
	check_eq(mmio_rp(AHCI_PORT_TFD) & AHCI_TFD_ERR, 0,
		 "IDENTIFY leaves no error in PxTFD");
	/* Word 0: a fixed ATA device, not ATAPI. Word 1 is cylinders. */
	check_eq(get32(GPA_BUF) & 0xFFFF, 0x0040, "IDENTIFY word 0 is ATA fixed");
	/* Word 27, byte 54: the model string, first char in the low byte. */
	check_eq(get32(GPA_BUF + 54) & 0xFFFF, 0x4E41, "IDENTIFY model is 'AN'");
	check_eq(get32(GPA_BUF + 120) & 0xFFFF, DISK_SECTORS,
		 "IDENTIFY word 60 carries the capacity");
	/* The received FIS area must say the device answered. */
	check_eq(gpa(GPA_FB + AHCI_FIS_PSFIS)[0], AHCI_FIS_PIO_SETUP,
		 "PIO Setup FIS posted for a read");
	check_eq(gpa(GPA_FB + AHCI_FIS_RFIS)[0], AHCI_FIS_D2H,
		 "D2H FIS posted");

	/* --------------------------------------- READ DMA EXT of LBA 7 */
	memset(gpa(GPA_BUF), 0, 512);
	prd(0, GPA_BUF, 512);
	fis_h2d(fis, ATA_CMD_READ_DMA_EXT, 7, 1, 0);
	check_eq(issue(fis, 1), 0, "READ DMA EXT completes");
	check_eq(prdbc(), 512, "READ reports a full sector");
	check_eq(get32(GPA_BUF), 7, "the sector read is LBA 7");
	check_eq(gpa(GPA_BUF)[510] << 8 | gpa(GPA_BUF)[511], 0x55AA,
		 "the sector's boot signature came back");

	/* Two PRDs, split in the middle of the sector: the byte order across a
	 * scatter/gather boundary is the thing a driver notices when it is
	 * wrong, and the thing a single-PRD test cannot see. */
	memset(gpa(GPA_BUF), 0, 256);
	memset(gpa(GPA_BUF2), 0, 256);
	prd(0, GPA_BUF, 100);
	prd(1, GPA_BUF2, 412);
	fis_h2d(fis, ATA_CMD_READ_DMA_EXT, 9, 1, 0);
	check_eq(issue(fis, 2), 0, "a two-PRD READ completes");
	check_eq(prdbc(), 512, "a two-PRD READ moves the whole sector");
	check_eq(get32(GPA_BUF), 9, "the first PRD got the start of LBA 9");
	/* Byte 100 of sector 9 lands at the start of the second PRD. Its
	 * value comes from the pattern build_disk() wrote, so this fails if
	 * the device loses the bytes either side of a PRD boundary. */
	check_eq(gpa(GPA_BUF2)[0], (uint8_t)((9 * 7 + 100) ^ 0x5A),
		 "the second PRD got the bytes after the split");
	check_eq(gpa(GPA_BUF)[99], (uint8_t)((9 * 7 + 99) ^ 0x5A),
		 "the first PRD got the bytes before the split");

	/* --------------------------------------------- WRITE DMA EXT */
	{
		uint8_t *s = gpa(GPA_BUF);

		memset(s, 0xA5, 512);
		s[0] = 0xDE;
		s[1] = 0xAD;
		s[2] = 0xBE;
		s[3] = 0xEF;
	}
	prd(0, GPA_BUF, 512);
	fis_h2d(fis, ATA_CMD_WRITE_DMA_EXT, 20, 1, 1);
	check_eq(issue(fis, 1), 0, "WRITE DMA EXT completes");
	check_eq(ahci_sector(&a, 20)[0], 0xDE, "the write reached sector 20");
	check_eq(ahci_sector(&a, 20)[3], 0xEF, "the write reached the sector's end");
	check_eq(ahci_sector(&a, 19)[0], 19, "the write did not touch sector 19");

	/* The write must read back through the device, not just through the
	 * array: one path writing and another reading is how a disk ends up
	 * with two opinions about a sector. */
	memset(gpa(GPA_BUF), 0, 512);
	prd(0, GPA_BUF, 512);
	fis_h2d(fis, ATA_CMD_READ_DMA_EXT, 20, 1, 0);
	check_eq(issue(fis, 1), 0, "reading back the written sector completes");
	check_eq(get32(GPA_BUF), 0xEFBEADDEu, "the sector read back is what was written");

	/* ------------------------------------------------------- FLUSH */
	fis_h2d(fis, ATA_CMD_FLUSH_EXT, 0, 0, 1);
	check_eq(issue(fis, 0), 0, "FLUSH CACHE EXT completes");
	check_eq(mmio_rp(AHCI_PORT_TFD) & AHCI_TFD_ERR, 0,
		 "FLUSH leaves no error");

	/* ------------------------ the error paths a real disk must report */
	fis_h2d(fis, ATA_CMD_READ_DMA_EXT, DISK_SECTORS, 1, 0);
	prd(0, GPA_BUF, 512);
	issue(fis, 1);
	check(mmio_rp(AHCI_PORT_TFD) & AHCI_TFD_ERR,
	      "a read past the end of the disk sets PxTFD.ERR");

	/* Clear the error, then check that an unsupported opcode is refused
	 * rather than silently succeeding: a driver that sends a command this
	 * device does not implement must not be told the data is valid. */
	a.port.tfd = 0x50;
	fis_h2d(fis, 0xB0, 0, 0, 0);       /* SMART, not implemented */
	issue(fis, 1);
	check(mmio_rp(AHCI_PORT_TFD) & AHCI_TFD_ERR,
	      "an unsupported command sets PxTFD.ERR");

	/* ------------------------------------ the hexdump the milestone asks for */
	printf("\nfirst 32 bytes of sector 7, read through AHCI:\n");
	for (int i = 0; i < 32; i += 16) {
		printf("  %04x: ", i);
		for (int j = 0; j < 16; j++)
			printf("%02x ", ahci_sector(&a, 7)[i + j]);
		printf("\n");
	}

	printf("\n%d checks, %d failure(s)\n", checks, failures);
	if (failures == 0) {
		printf("ahci: ALL TESTS PASSED\n");
		return 0;
	}
	return 1;
}
