#ifndef VMMON_PCI_H
#define VMMON_PCI_H

#include <stdint.h>

#include "devices.h"

struct vm;   /* pci.h is included by vm.h, so this must stay forward-only */

/*
 * pci.h - a minimal PCI host bridge, built the way a PC's config mechanism #1
 * works.
 *
 * WHY A PCI BRIDGE AT ALL
 *   virtio-blk is a PCI device, and every OS-level driver (Linux virtio_blk,
 *   Windows viostor) finds it the same way: scan bus 0, read the vendor/device
 *   IDs, walk the capability list. There is no shortcut that teaches the guest
 *   something it would not see on real hardware, so the bridge has to exist
 *   before any virtio work can be tested end to end.
 *
 * WHAT IS MODELLED
 *   * Config mechanism #1: 0xCF8 (address) and 0xCFC..0xCFF (data).
 *   * Bus 0 only, one function per slot (no multi-function devices yet).
 *   * A BAR allocator: writes of 0xFFFFFFFF probe a BAR's size, then the
 *     assigned base is stored. Windows and Linux both rely on this handshake.
 *   * A capability list per function, which is how modern virtio advertises
 *     its register layouts.
 *
 * WHAT IS NOT MODELLED (deliberately, for now)
 *   PCIe ECAM, MSI/MSI-X, bridges behind bus 0, and real interrupt routing. A
 *   driver that needs MSI will fall back to polling in this VMM, which is why
 *   the virtio device implements the queue and not the interrupt path yet.
 */

#define PCI_CONFIG_ADDR 0x0CF8  /* CONFIG_ADDRESS, 32-bit */
#define PCI_CONFIG_DATA 0x0CFC  /* CONFIG_DATA, 32-bit window 0xCFC..0xCFF */
#define PCI_MAX_BAR     6

struct pci_bar {
	uint32_t size;      /* bytes, power of two; 0 = BAR not implemented */
	uint32_t base;      /* assigned by the guest; 0 after reset */
	int      is_mmio;   /* this milestone: always 1 when size != 0 */
};

struct pci_device {
	/* Who we are. Real IDs for devices we actually emulate: a guest driver
	 * binds to them, so inventing numbers would mean writing a driver. */
	uint16_t vendor_id;
	uint16_t device_id;
	uint8_t  revision;
	uint8_t  class_code;    /* 0x01 storage, 0x02 network, ... */
	uint8_t  subclass;
	uint8_t  prog_if;

	struct pci_bar bars[PCI_MAX_BAR];

	/*
	 * Back door to the MMIO window this function exposes: the bridge tells
	 * the VM where the function's MMIO lives once the guest has assigned the
	 * BAR. Without this the BAR would be a number the guest believes in and
	 * nobody routes.
	 */
	struct device_ops *mmio_ops;   /* NULL: this function has no MMIO  */
	void             *mmio_data;
	int               mmio_bar;    /* which BAR carries the registers  */

	uint16_t command;       /* PCI command register, kept for the guest */

	/*
	 * The BAR address the guest assigned, in bytes, or 0 while unassigned.
	 * The bridge updates this whenever the guest programs a BAR: a device
	 * that decodes registers by offset needs to know where its window ended
	 * up, and with more than one function on the bus "the BAR is at
	 * 0xFE000000" is no longer a safe assumption.
	 */
	uint32_t bar_base[PCI_MAX_BAR];

	/* Config writes the device wants to know about (command register,
	 * driver-selected BARs, virtio device status). */
	void (*config_write)(struct pci_device *dev, uint8_t offset,
			     uint32_t value, int width);
	uint32_t (*config_read)(struct pci_device *dev, uint8_t offset,
				int width);

	/*
	 * Capability list, flattened: { id, next_offset, len, payload... }.
	 * The bridge copies `payload` bytes at `offset` in config space and
	 * chains the pointers, so a device describes its caps once.
	 */
	const struct pci_capability *caps;
	int ncaps;

	void *priv;
};

struct pci_capability {
	uint8_t id;
	uint8_t offset;     /* config-space offset of the 4-byte header */
	uint8_t len;        /* total bytes including the 2-byte header */
	const uint8_t *body;/* len - 2 bytes of capability-specific data */
};

/*
 * The host bridge: bus 0, function 0, one device per slot. Opaque on purpose --
 * devices attach through pci_host_add() and never poke at the slot table.
 * Storage for it lives in the caller (main.c), like every other device.
 */
#define PCI_HOST_SLOTS 32

struct pci_host {
	void *slots[PCI_HOST_SLOTS];
	int ndevs;
	uint32_t addr_port;   /* last value written to 0xCF8, for diagnostics */
};

void pci_host_init(struct pci_host *host);

/*
 * Let the VM resolve a guest access to `slot`'s MMIO window. The VM calls this
 * for any MMIO exit no registered device claims; it returns 0 if the slot has no
 * function, no MMIO BAR, or the access is outside the BAR. The bridge cannot do
 * this itself: routing must go through the device that owns the registers.
 */
int pci_host_mmio(struct vm *vm, struct pci_host *host, uint64_t addr,
		  int width, int is_write, uint64_t value, uint32_t *result);

/*
 * Attach a function at `slot` (0..31) on bus 0. Returns 0, or -1 if the slot is
 * taken / out of range. The device struct must outlive the host (it is static
 * storage in practice, one per emulated device).
 */
int pci_host_add(struct pci_host *host, int slot, struct pci_device *dev);

/* The device_ops that exposes the two config ports to the guest. `data` is a
 * struct pci_host *. Register it before any PCI device so a guest scanning the
 * bus never sees a window with no bridge behind it. */
extern const struct device_ops pci_host_ops;

/*
 * The host bridge itself, at 00:00.0, as a device.
 *
 * This is not the same thing as pci_host_ops. That one is the *window* -- the
 * two I/O ports a guest uses to reach config space. This one is the *function*
 * that answers from slot 0, and until now the slot was empty.
 *
 * An empty slot 0 is a bus with no host bridge on it, and a firmware notices:
 * UEFI's PciHostBridgeDxe walks every slot, builds a root bridge per bus, and
 * has nothing to attach bus 0 to. It does not fail loudly. It ends up with a
 * bus that has no windows, and then cannot hand a BAR out to anything.
 *
 * The identity is QEMU's i440FX (8086:1237), because that is the machine every
 * x86 firmware in existence has been tested against. Making up a vendor pair
 * here would mean the firmware has never seen this machine before, and the
 * quirks it applies to unknown host bridges are the ones that do not boot.
 */
#define PCI_HOST_VENDOR  0x8086
#define PCI_HOST_DEVICE  0x1237

extern struct pci_device pci_host_bridge;

#endif /* VMMON_PCI_H */
