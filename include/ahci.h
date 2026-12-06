#ifndef VMMON_AHCI_H
#define VMMON_AHCI_H

#include <stddef.h>
#include <stdint.h>

#include "devices.h"

struct vm;   /* ahci.h is included by vm.h, so this must stay forward-only */

/*
 * ahci.h - a SATA AHCI controller with a raw disk image behind it.
 *
 * WHY AHCI AND NOT VIRTIO
 *   Windows 11 and UEFI both ship an AHCI driver. Neither ships a virtio-blk
 *   driver. Handing a guest a virtio disk means the guest needs a driver this
 *   VMM cannot supply, which is fine for Linux (in-tree) and fatal for Windows
 *   (out-of-tree, signed, and not ours to install). AHCI is the interface the
 *   disk controller on a real PC speaks, so the driver is already there.
 *
 * WHAT IS MODELLED
 *   * One HBA, one port, one ATA disk. Class code 0x0106 (SATA AHCI), BAR5 is
 *     the ABAR - 4 KiB of registers.
 *   * The register set a driver actually walks: CAP, GHC, PI, VS, and per port
 *     CLB/FB/CMD/TFD/SIG/SSTS/SERR/CI.
 *   * The command path: a Command List entry points at a Command Table, whose
 *     header points at PRDs. The device reads that structure out of guest
 *     memory and answers the command.
 *   * Commands: IDENTIFY DEVICE, READ DMA EXT, WRITE DMA EXT, FLUSH CACHE EXT.
 *
 * WHY THE DATA PATH CAN BE SO DIRECT
 *   On real hardware AHCI is a bus master: it DMAs between the disk and the
 *   addresses in the PRDs. This VMM owns guest RAM as ordinary host memory, and
 *   the ABAR is a trapped MMIO window, so the same bytes are reachable by
 *   pointer. The device therefore reads the command list, the command table and
 *   the PRDs out of guest RAM directly and copies to and from the image. The
 *   guest cannot tell the difference -- which is the point: it is the same
 *   interface a real controller exposes, not a simpler one.
 *
 * WHAT IS NOT MODELLED
 *   * Port multipliers, hotplug, NCQ, and interrupts. Every command completes
 *     synchronously, before PxCI is cleared, so a polling driver sees the result
 *     and an interrupt-driven one still works because the completion is already
 *     there when it looks.
 *   * SATA link negotiation: SSTS always reports a device present.
 *   * ATAPI. This is a disk, and the signature says so (0x00000101).
 */

#define AHCI_ABAR_SIZE     0x1000
#define AHCI_MAX_PORTS     32
#define AHCI_PORT_REGS     0x80
#define AHCI_PORT_BASE     0x100

/* Generic host control */
#define AHCI_REG_CAP       0x00
#define AHCI_REG_GHC       0x04
#define AHCI_REG_IS        0x08
#define AHCI_REG_PI        0x0C
#define AHCI_REG_VS        0x10
#define AHCI_REG_CCC_CTL   0x14
#define AHCI_REG_CCC_PORTS 0x18

#define AHCI_GHC_HR        (1u << 0)     /* HBA reset, self-clearing */
#define AHCI_GHC_IE        (1u << 1)
#define AHCI_GHC_AE        (1u << 31)    /* AHCI enable */

#define AHCI_CAP_S64A      (1u << 31)
#define AHCI_CAP_SAM       (1u << 18)
#define AHCI_CAP_SSS       (1u << 27)

/* Port registers, relative to AHCI_PORT_BASE + n * AHCI_PORT_REGS */
#define AHCI_PORT_CLB      0x00          /* command list base, low           */
#define AHCI_PORT_CLBU     0x04          /* ... high                         */
#define AHCI_PORT_FB       0x08          /* FIS base, low                    */
#define AHCI_PORT_FBU      0x0C          /* ... high                         */
#define AHCI_PORT_IS       0x10          /* interrupt status                 */
#define AHCI_PORT_IE       0x14
#define AHCI_PORT_CMD      0x18
#define AHCI_PORT_TFD      0x20          /* task file data                   */
#define AHCI_PORT_SIG      0x24          /* 0x00000101 for an ATA disk       */
#define AHCI_PORT_SSTS     0x28
#define AHCI_PORT_SCTL     0x2C
#define AHCI_PORT_SERR     0x30
#define AHCI_PORT_SACT     0x34
#define AHCI_PORT_CI       0x38          /* command issue                    */

#define AHCI_CMD_ST        (1u << 0)     /* start                             */
#define AHCI_CMD_SUD       (1u << 1)     /* spin-up device                    */
#define AHCI_CMD_POD       (1u << 2)     /* power on device                   */
#define AHCI_CMD_CLO       (1u << 3)     /* command list override             */
#define AHCI_CMD_FRE       (1u << 4)     /* FIS receive enable                */
#define AHCI_CMD_FR        (1u << 14)    /* FIS receive running (read only)   */
#define AHCI_CMD_CR        (1u << 15)    /* command list running (read only)  */
#define AHCI_CMD_ATAPI     (1u << 24)
#define AHCI_CMD_CPD       (1u << 20)

#define AHCI_TFD_ERR       (1u << 0)
#define AHCI_TFD_DRQ       (1u << 3)
#define AHCI_TFD_BSY       (1u << 7)

#define AHCI_SSTS_DET_PRESENT 3u         /* device present, link up           */
#define AHCI_SIG_ATA       0x00000101u

/* FIS types */
#define AHCI_FIS_H2D       0x27
#define AHCI_FIS_D2H       0x34
#define AHCI_FIS_PIO_SETUP 0x5F

/* Offsets inside a 256-byte received FIS area */
#define AHCI_FIS_DSFIS     0x00
#define AHCI_FIS_PSFIS     0x20
#define AHCI_FIS_RFIS      0x40
#define AHCI_FIS_SDBFIS    0x58
#define AHCI_FIS_UFIS      0x60

/* ATA commands this device executes. */
#define ATA_CMD_READ_DMA_EXT  0x25
#define ATA_CMD_WRITE_DMA_EXT 0x35
#define ATA_CMD_FLUSH_EXT     0xEA
#define ATA_CMD_IDENTIFY      0xEC

/* Registers OVMF's / Windows' AHCI driver treats as "this is an ATA disk". */
#define ATA_SECTOR_SIZE 512
#define ATAINFO_WORDS   256     /* an IDENTIFY DEVICE response is 512 bytes */
#define AHCI_PRDT_MAX   8       /* PRD entries this device will walk */

struct ahci_disk {
	uint8_t *data;          /* the raw image, in host memory */
	uint64_t sectors;
	int writable;
	int dirty;              /* write back on teardown */
};

struct ahci_port {
	uint32_t clb;
	uint32_t clbu;
	uint32_t fb;
	uint32_t fbu;
	uint32_t is;
	uint32_t ie;
	uint32_t cmd;
	uint32_t tfd;
	uint32_t serr;
	uint32_t sact;
	uint32_t ci;
};

struct ahci_dev {
	struct ahci_disk disk;
	struct ahci_port port;

	/* Controller-level state */
	uint32_t ghc;
	uint32_t cap;
	uint64_t abar_base;    /* where the guest put BAR5, 0 = unassigned */

	/* Counters: an AHCI device that never sees a command is a device the
	 * firmware did not find, and the two look identical from the guest. */
	unsigned long commands;
	unsigned long reads;
	unsigned long writes;
	unsigned long flushes;
	unsigned long errors;

	/* Last error, for the log and for the acceptance test. */
	char last_error[96];
};

extern const struct device_ops ahci_ops;

/* Attach a disk image. `data` stays owned by the caller (main.c loads it); this
 * device only reads and writes it. */
void ahci_init(struct ahci_dev *a, uint8_t *data, uint64_t length, int writable);

/* Fill `pci` in as the AHCI function: class 0x01/0x06, BAR5 = ABAR.
 * `pci` is a struct pci_device owned by the caller. */
struct pci_device;
void ahci_pci_device(struct ahci_dev *a, struct pci_device *pci);

/* Guest physical -> host pointer into the disk image, or NULL. Used by the
 * acceptance test and by nothing else. */
const uint8_t *ahci_sector(const struct ahci_dev *a, uint64_t lba);

#endif /* VMMON_AHCI_H */
