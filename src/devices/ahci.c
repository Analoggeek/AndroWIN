/*
 * devices/ahci.c - a SATA AHCI controller, one port, one disk.
 *
 * The shape of this file follows the two halves of the interface:
 *
 *   the register window (ABAR, BAR5)  -- 4 KiB of trapped MMIO. Everything a
 *   driver does starts and ends here, and none of it may be wrong: GHC.AE
 *   gates all register access, PxTFD says whether the port is busy, PxCI is
 *   how a command is issued and PxSIG is how the driver learns what kind of
 *   device is attached.
 *
 *   the command engine -- the driver builds a Command List entry, a Command
 *   Table and a table of PRDs in *guest* memory and then sets a bit in PxCI.
 *   This device reads those structures straight out of guest RAM (see the note
 *   in ahci.h about why that is legitimate here), executes the ATA command
 *   against the raw image, writes back the received FIS area, and clears PxCI.
 *
 * Synchronous execution is a deliberate choice. A real controller takes a
 * variable number of microseconds and raises an interrupt; a driver that polls
 * must cope with either, and a driver that waits for an interrupt will find its
 * command already complete. Doing the work inside the MMIO write means there is
 * no "in flight" state to get wrong, and no timer to advance.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ahci.h"
#include "log.h"
#include "pci.h"
#include "vm.h"

void ahci_init(struct ahci_dev *a, uint8_t *data, uint64_t length, int writable)
{
	if (a == NULL)
		return;
	memset(a, 0, sizeof(*a));
	a->disk.data = data;
	a->disk.sectors = length / ATA_SECTOR_SIZE;
	a->disk.writable = writable;
	a->ghc = AHCI_GHC_AE;
	/*
	 * CAP is read before anything else and every field in it changes how the
	 * driver behaves:
	 *   NP    - number of ports minus one, so 0 = one port.
	 *   SAM   - stagger spin-up supported. No: one device, already spinning.
	 *   SSS   - staggered spin-up, same.
	 *   S64A  - 64-bit addressing. Yes: the driver will then write the high
	 *           halves of the base registers, and honouring them is no
	 *           harder than ignoring them.
	 */
	a->cap = AHCI_CAP_S64A;
	a->port.tfd = 0x50;     /* DRDY | DSC: ready, no error, no DRQ */
	log_info("ahci: one ATA disk, %llu sectors (%llu MiB), %s",
		 (unsigned long long)a->disk.sectors,
		 (unsigned long long)(a->disk.sectors / 2048),
		 writable ? "read-write" : "read-only");
}

const uint8_t *ahci_sector(const struct ahci_dev *a, uint64_t lba)
{
	if (a == NULL || a->disk.data == NULL || lba >= a->disk.sectors)
		return NULL;
	return a->disk.data + lba * ATA_SECTOR_SIZE;
}

/* ------------------------------------------------------------ guest memory */

/*
 * Guest physical to host pointer, or NULL if the range is not in RAM.
 *
 * The command structures live in guest RAM and nowhere else: a driver may not
 * put them in MMIO, and if it did the address would not resolve, so the command
 * fails loudly instead of corrupting something.
 */
static uint8_t *guest_ptr(struct vm *vm, uint64_t gpa, uint64_t len)
{
	if (vm == NULL || vm->ram == NULL)
		return NULL;
	if (gpa >= (uint64_t)vm->ram_size)
		return NULL;
	if (len > (uint64_t)vm->ram_size - gpa)
		return NULL;
	return (uint8_t *)vm->ram + gpa;
}

static uint32_t rd32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
	       ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* --------------------------------------------------------------- registers */

static uint32_t ahci_read(struct ahci_dev *a, uint64_t off, int width)
{
	uint32_t v;

	if (off >= AHCI_PORT_BASE) {
		unsigned port = (unsigned)((off - AHCI_PORT_BASE) / AHCI_PORT_REGS);
		uint32_t po = (uint32_t)((off - AHCI_PORT_BASE) % AHCI_PORT_REGS);

		if (port >= AHCI_MAX_PORTS || port != 0)
			return 0;       /* only port 0 is implemented */
		switch (po) {
		case AHCI_PORT_CLB:  v = a->port.clb; break;
		case AHCI_PORT_CLBU: v = a->port.clbu; break;
		case AHCI_PORT_FB:   v = a->port.fb; break;
		case AHCI_PORT_FBU:  v = a->port.fbu; break;
		case AHCI_PORT_IS:   v = a->port.is; break;
		case AHCI_PORT_IE:   v = a->port.ie; break;
		case AHCI_PORT_CMD:
			/*
			 * CR and FR are the "engine is running" bits and they
			 * follow ST and FRE. A driver that sets ST and spins on
			 * CR expects 1; one that clears ST expects 0.
			 */
			v = a->port.cmd;
			if (a->port.cmd & AHCI_CMD_ST)
				v |= AHCI_CMD_CR;
			else
				v &= ~AHCI_CMD_CR;
			if (a->port.cmd & AHCI_CMD_FRE)
				v |= AHCI_CMD_FR;
			else
				v &= ~AHCI_CMD_FR;
			break;
		case AHCI_PORT_TFD:  v = a->port.tfd; break;
		case AHCI_PORT_SIG:  v = AHCI_SIG_ATA; break;
		case AHCI_PORT_SSTS: v = AHCI_SSTS_DET_PRESENT; break;
		case AHCI_PORT_SCTL: v = 0; break;
		case AHCI_PORT_SERR: v = a->port.serr; break;
		case AHCI_PORT_SACT: v = a->port.sact; break;
		case AHCI_PORT_CI:   v = a->port.ci; break;
		default:             v = 0; break;
		}
	} else {
		switch (off) {
		case AHCI_REG_CAP:       v = a->cap; break;
		case AHCI_REG_GHC:       v = a->ghc; break;
		case AHCI_REG_IS:        v = 0; break;
		case AHCI_REG_PI:        v = 1; break;  /* port 0 implemented */
		case AHCI_REG_VS:        v = 0x00010300; break;
		case AHCI_REG_CCC_CTL:   v = 0; break;
		case AHCI_REG_CCC_PORTS: v = 0; break;
		default:                 v = 0; break;
		}
	}
	/* Narrow reads take the byte lane the address selects. */
	if (width == 1)
		return (v >> (8 * (off & 3))) & 0xFF;
	if (width == 2)
		return (v >> (8 * (off & 2))) & 0xFFFF;
	return v;
}

/* --------------------------------------------------------- received FISes */

/*
 * Write the received FIS area the driver will look at.
 *
 * edk2 waits for a PIO Setup FIS at +0x20 for a read and a D2H FIS at +0x40 for
 * everything, and decides success from the byte count written back to the
 * command header rather than from the FIS. Both are written anyway, because
 * QEMU does and drivers have come to rely on it.
 */
static void post_fises(struct vm *vm, struct ahci_dev *a, uint32_t len,
		       uint8_t lba_low, int is_write)
{
	uint8_t *fis;
	uint8_t *d2h;

	if (a->port.fb == 0)
		return;
	fis = guest_ptr(vm, a->port.fb + AHCI_FIS_PSFIS, 0x20);
	if (fis != NULL) {
		memset(fis, 0, 0x20);
		fis[0] = AHCI_FIS_PIO_SETUP;
		fis[1] = 0x80;                  /* interrupt bit */
		fis[2] = 0x01;                  /* status: ready */
		fis[3] = is_write ? 0x00 : 0x08; /* DRQ once data is waiting */
		fis[4] = lba_low;
		/* Transfer count in bytes at offset 12: a driver that trusts this
		 * instead of its own count is one that has met a device that
		 * reports it wrong. */
		fis[12] = (uint8_t)len;
		fis[13] = (uint8_t)(len >> 8);
	}
	d2h = guest_ptr(vm, a->port.fb + AHCI_FIS_RFIS, 0x20);
	if (d2h != NULL) {
		memset(d2h, 0, 0x20);
		d2h[0] = AHCI_FIS_D2H;
		d2h[1] = 0x80;
		d2h[2] = 0x41;                  /* DRDY | DSC */
		d2h[3] = 0;
		d2h[4] = lba_low;
	}
}

/* ---------------------------------------------------------- IDENTIFY data */

/*
 * The 256-word IDENTIFY DEVICE response, built once at init.
 *
 * Every value here is one a driver reads and branches on. The short list:
 *   0     general configuration, bit 15 clear = ATA (not ATAPI)
 *   49    capabilities: bit 9 LBA, bit 8 DMA
 *   53    words 64-70 valid
 *   60-61 sectors, LBA-28
 *   63    multiword DMA modes
 *   64    PIO modes
 *   80    major version
 *   83    LBA48 supported
 *   88    Ultra DMA modes
 *   100-103 sectors, LBA-48. This is the one a modern driver uses, and a zero
 *       here means the disk has no capacity as far as UEFI is concerned.
 *
 * Text is stored unpacked per word: the *first* character of each pair is in
 * the low byte, so "AN" is the word 0x4E41. The other order looks right in a
 * hexdump of the raw bytes and reads back as "NA" to every driver.
 */
static void build_identify(const struct ahci_dev *a, uint16_t *id)
{
	uint64_t sectors = a->disk.sectors;
	static const char model[40] = "ANDROWIN AHCI DISK                      ";
	static const char serial[20] = "ANDROWIN0001        ";
	static const char fw[4] = "1.0 ";
	int i;

	memset(id, 0, ATAINFO_WORDS * 2);
	id[0] = 0x0040;
	id[1] = 0x3FFF;
	id[3] = 16;
	id[6] = 63;
	for (i = 0; i < 10; i++)
		id[10 + i] = (uint16_t)((uint8_t)serial[i * 2] |
					((uint8_t)serial[i * 2 + 1] << 8));
	for (i = 0; i < 2; i++)
		id[23 + i] = (uint16_t)((uint8_t)fw[i * 2] |
					((uint8_t)fw[i * 2 + 1] << 8));
	for (i = 0; i < 20; i++)
		id[27 + i] = (uint16_t)((uint8_t)model[i * 2] |
					((uint8_t)model[i * 2 + 1] << 8));
	id[47] = 0x8001;                 /* max multiple sector transfer */
	id[49] = 0x0F00;                 /* LBA, DMA, IORDY */
	id[53] = 0x0006;
	id[60] = (uint16_t)(sectors & 0xFFFF);
	id[61] = (uint16_t)(sectors >> 16);
	id[63] = 0x0007;
	id[64] = 0x0004;
	id[65] = 120;
	id[66] = 120;
	id[67] = 120;
	id[68] = 120;
	id[80] = 0x0078;                 /* ATA-6 */
	id[81] = 0x0020;
	id[82] = 0x4000 | 0x0200 | 0x0001; /* LBA48, FLUSH CACHE, SMART */
	id[83] = 0x4400;
	id[84] = 0x4000;
	id[86] = 0x0400 | 0x0200;
	id[87] = 0x4000;
	id[88] = 0x003F;
	id[100] = (uint16_t)(sectors & 0xFFFF);
	id[101] = (uint16_t)(sectors >> 16);
	id[102] = (uint16_t)(sectors >> 32);
	id[103] = (uint16_t)(sectors >> 48);
	/* "ANDROWIN", first character in the low byte of each word. */
	id[108] = 0x4E41;
	id[109] = 0x5244;
	id[110] = 0x574F;
	id[111] = 0x4E49;
	id[255] = 0x0001;
}

/* ------------------------------------------------------------ command path */

/*
 * Execute one command from the command list.
 *
 * The Command List entry (32 bytes at CLB + slot*32, 32 slots per port):
 *   0  CFIS   command FIS length in dwords (bits 0-4), W bit 6 (write)
 *   2  PRDTL  PRD table length in entries
 *   4  PRDBC  PRD byte count -- the device writes this back
 *   8  CTBA   command table base, low
 *   12 CTBAU  high
 *
 * The Command Table: CFIS at 0, ACMD at 0x40, reserved to 0x80, PRDT at 0x80.
 */
static int execute_command(struct vm *vm, struct ahci_dev *a, unsigned slot)
{
	uint8_t *cl;
	uint32_t entry;
	uint32_t flen;
	uint8_t opcode;
	uint32_t ctba;
	uint8_t *ct;
	uint64_t lba;
	uint32_t count;
	uint32_t bytes;
	uint32_t prdtl;
	uint32_t i;
	uint32_t moved = 0;

	if (a->port.clb == 0) {
		snprintf(a->last_error, sizeof(a->last_error),
			 "command issued with no command list base");
		return -1;
	}
	entry = a->port.clb + slot * 32;
	cl = guest_ptr(vm, entry, 32);
	if (cl == NULL) {
		snprintf(a->last_error, sizeof(a->last_error),
			 "command list entry %u at 0x%x is outside RAM", slot,
			 entry);
		return -1;
	}
	flen = cl[0] & 0x1F;
	prdtl = (uint32_t)cl[2] | ((uint32_t)cl[3] << 8);
	ctba = rd32(cl + 8);
	ct = guest_ptr(vm, ctba, 0x40);
	if (flen == 5 && ct == NULL) {
		snprintf(a->last_error, sizeof(a->last_error),
			 "command table at 0x%x is outside RAM", ctba);
		return -1;
	}
	if (flen != 5) {
		/* Every command this device executes carries a Register H2D FIS,
		 * which is always five dwords. Anything else is a driver bug we
		 * would rather report than guess at. */
		snprintf(a->last_error, sizeof(a->last_error),
			 "command FIS length %u dwords, expected 5", flen);
		return -1;
	}
	/* CFIS: type 0x27, flags, command, feature, lba0-2, device, lba3-5,
	 * feature1-2, count0-1. All the LBA and count fields are big-endian. */
	if (ct[0] != AHCI_FIS_H2D) {
		snprintf(a->last_error, sizeof(a->last_error),
			 "FIS type 0x%02x, expected 0x27", ct[0]);
		return -1;
	}
	opcode = ct[2];
	lba = (uint64_t)ct[4] | ((uint64_t)ct[5] << 8) |
	      ((uint64_t)ct[6] << 16);
	lba |= ((uint64_t)ct[8] << 24) | ((uint64_t)ct[9] << 32) |
	       ((uint64_t)ct[10] << 40);
	/* Sector count: the low byte at 12, the high byte at 13. A count of 0
	 * means 65536 sectors, which is why this is computed in 32 bits. */
	count = (uint32_t)ct[12] | ((uint32_t)ct[13] << 8);
	bytes = count * ATA_SECTOR_SIZE;

	a->commands++;
	switch (opcode) {
	case ATA_CMD_IDENTIFY: {
		uint16_t id[ATAINFO_WORDS];
		uint8_t *dst;

		build_identify(a, id);
		/* IDENTIFY transfers 512 bytes from the device to the host. */
		dst = NULL;
		for (i = 0; i < prdtl && i < AHCI_PRDT_MAX && moved < 512; i++) {
			uint8_t *e = guest_ptr(vm, ctba + 0x80 + i * 16, 16);
			uint64_t dba;
			uint32_t dbc, n;

			if (e == NULL)
				break;
			dba = (uint64_t)rd32(e) | ((uint64_t)rd32(e + 4) << 32);
			dbc = (rd32(e + 12) & 0x3FFFFF) + 1;
			n = 512 - moved < dbc ? 512 - moved : dbc;
			dst = guest_ptr(vm, dba, n);
			if (dst == NULL) {
				snprintf(a->last_error, sizeof(a->last_error),
					 "IDENTIFY data at 0x%llx outside RAM",
					 (unsigned long long)dba);
				return -1;
			}
			memcpy(dst, (uint8_t *)id + moved, n);
			moved += n;
		}
		post_fises(vm, a, 512, 0, 0);
		break;
	}
	case ATA_CMD_READ_DMA_EXT:
	case ATA_CMD_WRITE_DMA_EXT: {
		int wr = opcode == ATA_CMD_WRITE_DMA_EXT;

		if (lba + count > a->disk.sectors) {
			snprintf(a->last_error, sizeof(a->last_error),
				 "%s lba %llu+%u past the end (%llu sectors)",
				 wr ? "write" : "read",
				 (unsigned long long)lba, count,
				 (unsigned long long)a->disk.sectors);
			return -1;
		}
		if (wr && !a->disk.writable) {
			snprintf(a->last_error, sizeof(a->last_error),
				 "write to a read-only disk image");
			return -1;
		}
		for (i = 0; i < prdtl && i < AHCI_PRDT_MAX && moved < bytes; i++) {
			uint8_t *e = guest_ptr(vm, ctba + 0x80 + i * 16, 16);
			uint64_t dba;
			uint32_t dbc, n;
			uint8_t *host;

			if (e == NULL)
				break;
			dba = (uint64_t)rd32(e) | ((uint64_t)rd32(e + 4) << 32);
			dbc = (rd32(e + 12) & 0x3FFFFF) + 1;
			/* An odd byte count is legal on the wire and meaningless
			 * for a sector transfer; round down to what we move. */
			n = bytes - moved < dbc ? bytes - moved : dbc;
			host = guest_ptr(vm, dba, n);
			if (host == NULL) {
				snprintf(a->last_error, sizeof(a->last_error),
					 "PRD data at 0x%llx+0x%x outside RAM",
					 (unsigned long long)dba, n);
				return -1;
			}
			if (wr) {
				memcpy(a->disk.data + lba * ATA_SECTOR_SIZE + moved,
				       host, n);
				a->disk.dirty = 1;
			} else {
				memcpy(host,
				       a->disk.data + lba * ATA_SECTOR_SIZE + moved,
				       n);
			}
			moved += n;
		}
		if (wr)
			a->writes++;
		else
			a->reads++;
		post_fises(vm, a, moved, (uint8_t)lba, wr);
		break;
	}
	case ATA_CMD_FLUSH_EXT:
		/* Nothing to do: writes reach the image as they happen. Report the
		 * completion anyway, because a driver that sends FLUSH before a
		 * clean shutdown will wait for it. */
		a->flushes++;
		a->disk.dirty = 1;
		post_fises(vm, a, 0, 0, 1);
		break;
	default:
		snprintf(a->last_error, sizeof(a->last_error),
			 "unsupported ATA command 0x%02x", opcode);
		a->errors++;
		log_warn("ahci: unsupported ATA command 0x%02x", opcode);
		return -1;
	}

	/* PRDBC: the byte count the device transferred. edk2 reads this and
	 * compares it against what it asked for; leaving it zero reads as "the
	 * command moved nothing" and is treated as a failure. */
	cl[4] = (uint8_t)moved;
	cl[5] = (uint8_t)(moved >> 8);
	cl[6] = (uint8_t)(moved >> 16);
	cl[7] = (uint8_t)(moved >> 24);
	return 0;
}

/* ------------------------------------------------------------- MMIO writes */

static void port_command(struct ahci_dev *a, uint32_t value)
{
	a->port.cmd = value & (AHCI_CMD_ST | AHCI_CMD_SUD | AHCI_CMD_POD |
			       AHCI_CMD_CLO | AHCI_CMD_FRE | AHCI_CMD_ATAPI |
			       AHCI_CMD_CPD);
}

static void ahci_write(struct vm *vm, struct ahci_dev *a, uint64_t off,
		       int width, uint32_t value)
{
	(void)width;
	if (off >= AHCI_PORT_BASE) {
		unsigned port = (unsigned)((off - AHCI_PORT_BASE) / AHCI_PORT_REGS);
		uint32_t po = (uint32_t)((off - AHCI_PORT_BASE) % AHCI_PORT_REGS);

		if (port >= AHCI_MAX_PORTS || port != 0)
			return;
		switch (po) {
		case AHCI_PORT_CLB:  a->port.clb = value; break;
		case AHCI_PORT_CLBU: a->port.clbu = value; break;
		case AHCI_PORT_FB:   a->port.fb = value; break;
		case AHCI_PORT_FBU:  a->port.fbu = value; break;
		case AHCI_PORT_IS:
			/* Write-one-to-clear, as on real hardware. */
			a->port.is &= ~value;
			break;
		case AHCI_PORT_IE:   a->port.ie = value; break;
		case AHCI_PORT_CMD:
			port_command(a, value);
			break;
		case AHCI_PORT_SERR: a->port.serr &= ~value; break;
		case AHCI_PORT_SACT: a->port.sact = value; break;
		case AHCI_PORT_CI: {
			uint32_t new_bits = value & ~a->port.ci;
			unsigned slot;

			/*
			 * Setting a bit in PxCI is the command. Execute it here,
			 * synchronously, and clear the bit before returning: by
			 * the time the driver reads PxCI the command is done,
			 * which is what a controller that finishes in zero
			 * microseconds looks like.
			 */
			for (slot = 0; slot < 32; slot++) {
				if (!(new_bits & (1u << slot)))
					continue;
				a->port.ci |= 1u << slot;
				if (a->port.cmd & AHCI_CMD_ST) {
					if (execute_command(vm, a, slot) < 0) {
						a->port.tfd |= AHCI_TFD_ERR;
						a->port.serr |= 1u << 11;
						log_warn("ahci: %s", a->last_error);
					} else {
						a->port.tfd = 0x50;
					}
					a->port.is |= 1u;
				}
				a->port.ci &= ~(1u << slot);
			}
			break;
		}
		default:
			break;
		}
		return;
	}

	switch (off) {
	case AHCI_REG_GHC:
		/*
		 * AE must be set before any other register is touched; a driver
		 * sets it first thing and never clears it.
		 *
		 * HR is a self-clearing reset: the hardware resets the HBA and
		 * clears the bit when it is done. A driver writes it and polls,
		 * so leaving it set is an infinite loop and clearing it
		 * immediately is the correct answer for a controller with
		 * nothing to reset.
		 */
		a->ghc = value & AHCI_GHC_AE;
		if (value & AHCI_GHC_IE)
			a->ghc |= AHCI_GHC_IE;
		if (!(value & AHCI_GHC_AE)) {
			/* Losing AE means the driver is telling us it is done. */
			log_debug("ahci: AE cleared");
		}
		break;
	case AHCI_REG_IS:
		/* write-one-to-clear */
		break;
	default:
		break;
	}
}

/* -------------------------------------------------------------- device ops */

static int ahci_dev_init(struct vm *vm, void *dev)
{
	(void)vm;
	(void)dev;
	return 0;
}

/*
 * The bridge hands us the absolute address the guest used. AHCI registers are
 * offsets from the ABAR, so the base has to be subtracted; the bridge tells us
 * the base through set_bar() before routing, which is why this cannot go stale
 * if the guest relocates the BAR.
 */
static void ahci_set_bar(void *dev, uint64_t base)
{
	struct ahci_dev *a = dev;

	if (a != NULL)
		a->abar_base = base;
}

static uint64_t abar_offset(const struct ahci_dev *a, uint64_t addr)
{
	return a->abar_base != 0 && addr >= a->abar_base ? addr - a->abar_base
							 : addr;
}

static uint32_t ahci_mmio_read(struct vm *vm, void *dev, uint64_t addr, int width)
{
	struct ahci_dev *a = dev;
	uint64_t off;

	(void)vm;
	if (a == NULL)
		return 0;
	off = abar_offset(a, addr);
	if (off >= AHCI_ABAR_SIZE)
		return 0;
	return ahci_read(a, off, width);
}

static void ahci_mmio_write(struct vm *vm, void *dev, uint64_t addr, int width,
			    uint32_t value)
{
	struct ahci_dev *a = dev;
	uint64_t off;

	if (a == NULL)
		return;
	off = abar_offset(a, addr);
	if (off >= AHCI_ABAR_SIZE)
		return;
	ahci_write(vm, a, off, width, value);
}

static void ahci_dev_destroy(struct vm *vm, void *dev)
{
	(void)vm;
	(void)dev;
}

const struct device_ops ahci_ops = {
	.name = "ahci",
	.mmio_base = 0,
	.mmio_size = AHCI_ABAR_SIZE,
	.init = ahci_dev_init,
	.set_bar = ahci_set_bar,
	.mmio_read = ahci_mmio_read,
	.mmio_write = ahci_mmio_write,
	.destroy = ahci_dev_destroy,
};

/* ------------------------------------------------------------------- PCI */

/*
 * The function the firmware will bind its AHCI driver to.
 *
 * Class 0x01 / 0x06 is "mass storage, SATA, AHCI 1.0": the subclass is what
 * tells a driver which of the several SATA programming interfaces it is, and
 * 0x06 is the only one that maps to AHCI. Getting this wrong is the classic
 * "the disk is on the bus but UEFI never mentions it" failure -- the driver is
 * the one thing the guest already has and we must not make it decline.
 *
 * Vendor 0x8086 / device 0x2829 (ICH9 AHCI) is a real ID pair, so a driver with
 * a hardware table finds a match instead of falling back to a generic path.
 */
void ahci_pci_device(struct ahci_dev *a, struct pci_device *pci)
{
	if (a == NULL || pci == NULL)
		return;
	memset(pci, 0, sizeof(*pci));
	pci->vendor_id = 0x8086;
	pci->device_id = 0x2829;
	pci->revision = 0x02;
	pci->class_code = 0x01;    /* mass storage controller */
	pci->subclass = 0x06;      /* SATA, AHCI 1.0           */
	pci->prog_if = 0x01;       /* AHCI 1.0 programming interface */
	/*
	 * BAR5 is the ABAR: 4 KiB, memory mapped, 32-bit. BAR0-4 are unused, which
	 * is what the AHCI spec says a controller that is not also an IDE
	 * controller looks like.
	 */
	pci->bars[5].size = AHCI_ABAR_SIZE;
	pci->bars[5].is_mmio = 1;
	pci->mmio_ops = (struct device_ops *)&ahci_ops;
	pci->mmio_data = a;
	pci->mmio_bar = 5;
	pci->priv = a;
}
