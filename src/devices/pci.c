/*
 * devices/pci.c - PCI config mechanism #1 host bridge.
 *
 * How it works, and why it looks this way:
 *
 *   1. The guest writes a 32-bit "address" to 0xCF8:
 *        bit 31    enable
 *        bits 30:24 reserved
 *        bits 23:16 bus
 *        bits 15:11 device (slot)
 *        bits 10:8  function
 *        bits 7:2   register (dword index)
 *        bits 1:0   always 0
 *      then does a 32/16/8-bit access at 0xCFC+offset.
 *
 *   2. Reading a device gives its identity from config space. Reading an empty
 *      slot must return 0xFFFFFFFF: every PCI driver probes by expecting all
 *      ones for "nothing here". Returning zeros makes drivers think they found
 *      a device with vendor ID 0 and hang.
 *
 *   3. A BAR is sized by the guest writing 0xFFFFFFFF into it and reading back
 *      the mask. We implement that (it is two lines) instead of hard-coding the
 *      base, because a driver that cannot size a BAR will not map it.
 *
 *   4. The capability list is how modern virtio advertises where its registers
 *      are (vendor-specific cap, id 0x09). The bridge does not interpret the
 *      bodies, it just presents them at the offsets the device chose.
 */
#include <string.h>

#include "log.h"
#include "pci.h"
#include "vm.h"

#define PCI_VENDOR_ID    0x00
#define PCI_DEVICE_ID    0x02
#define PCI_COMMAND      0x04
#define PCI_STATUS       0x06
#define PCI_REVISION     0x08
#define PCI_CLASS        0x0B
#define PCI_HEADER_TYPE  0x0E
#define PCI_BAR_BASE     0x10
#define PCI_CAP_PTR      0x34
#define PCI_INTERRUPT    0x3C

#define BAR_ALIGN_MASK   0xFFFFFFF0u   /* BARs are 16-byte aligned */

void pci_host_init(struct pci_host *host)
{
	if (host == NULL)
		return;
	memset(host, 0, sizeof(*host));
}

int pci_host_add(struct pci_host *host, int slot, struct pci_device *dev)
{
	if (host == NULL || dev == NULL || slot < 0 || slot > 31)
		return -1;
	if (host->slots[slot] != NULL) {
		const struct pci_device *old = host->slots[slot];

		log_error("pci: slot %d already occupied by %04x:%04x", slot,
			  old->vendor_id, old->device_id);
		return -1;
	}
	host->slots[slot] = dev;
	host->ndevs++;
	log_debug("pci: slot %d = %04x:%04x (class %02x:%02x)",
		  slot, dev->vendor_id, dev->device_id, dev->class_code,
		  dev->subclass);
	return 0;
}

static struct pci_device *pci_find(struct pci_host *host, unsigned slot)
{
	if (host == NULL || slot >= PCI_HOST_SLOTS)
		return NULL;
	return host->slots[slot];
}

/* ------------------------------------------------------------------ BARs */

/*
 * BAR sizing: the guest writes all ones and reads back the mask. We store the
 * size, and while the BAR is in "probe" state (mask written, base not yet
 * committed) a read must not report the assigned base. Keeping a separate flag
 * is what stops the classic "driver assigns 0xFFFFFFF0 as a base" bug.
 */
static uint32_t bar_read(struct pci_device *dev, int i, int *probing)
{
	struct pci_bar *b = &dev->bars[i];

	*probing = 0;
	if (b->size == 0)
		return 0;               /* unimplemented BAR reads back as 0 */
	if (b->base == 0xFFFFFFF0u) {
		*probing = 1;
		/* Size mask: clear the low bits, keep the type nibble. */
		return (uint32_t)(~((uint64_t)b->size - 1) & BAR_ALIGN_MASK);
	}
	return b->base & BAR_ALIGN_MASK;
}

static void bar_write(struct pci_device *dev, int i, uint32_t value)
{
	struct pci_bar *b = &dev->bars[i];

	if (b->size == 0)
		return;
	/* A write of all ones is the sizing probe, not an assignment. */
	if ((value & BAR_ALIGN_MASK) == BAR_ALIGN_MASK)
		b->base = 0xFFFFFFF0u;
	else if ((value & BAR_ALIGN_MASK) == 0)
		b->base = 0;            /* guest disabled the mapping */
	else
		b->base = value & BAR_ALIGN_MASK;
	/* Publish it for the device, which decodes register offsets from it. A
	 * probing (all ones) or disabled (zero) BAR is not an address. */
	dev->bar_base[i] = (b->base == 0xFFFFFFF0u || b->base == 0) ?
			   0 : b->base;
	log_debug("pci: BAR%d write 0x%08x -> base 0x%08x (size 0x%x)",
		  i, value, b->base, b->size);
}

/* ----------------------------------------------------------------- config */

static uint32_t pci_cap_read(const struct pci_device *dev, unsigned off,
			     unsigned size)
{
	const struct pci_capability *cap = NULL;
	int i;

	for (i = 0; i < dev->ncaps; i++)
		if (off >= dev->caps[i].offset &&
		    off < dev->caps[i].offset + dev->caps[i].len) {
			cap = &dev->caps[i];
			break;
		}
	if (cap == NULL)
		return 0;

	/* Header: id, next pointer, then the device's own bytes. */
	if (off == cap->offset) {
		/* id, next-capability pointer, then two bytes the spec keeps
		 * zero for a vendor-specific capability. */
		uint32_t next = (uint32_t)(i + 1 < dev->ncaps
					   ? dev->caps[i + 1].offset : 0);

		return (uint32_t)cap->id | (next << 8);
	}
	{
		unsigned rel = off - cap->offset;   /* 2..len-1 */
		uint32_t v = 0;
		unsigned b;

		for (b = 0; b < size && rel + b < cap->len; b++)
			v |= (uint32_t)cap->body[rel - 2 + b] << (8 * b);
		return v;
	}
}

/* Read `size` bytes of config space dword `reg` at byte offset `off`. */
static uint32_t pci_config_read(struct pci_device *dev, uint8_t off, int size)
{
	uint32_t dword = 0;

	(void)size;   /* byte extraction below covers every access width */

	/* Identity and layout fields. */
	switch (off & ~3u) {
	case PCI_VENDOR_ID:
		dword = dev->vendor_id | ((uint32_t)dev->device_id << 16);
		break;
	case PCI_COMMAND:
		dword = dev->command;
		break;
	case PCI_REVISION:
		dword = dev->revision | ((uint32_t)dev->prog_if << 8) |
			((uint32_t)dev->subclass << 16) |
			((uint32_t)dev->class_code << 24);
		break;
	case PCI_HEADER_TYPE:
		dword = 0x00;           /* type 0: a normal endpoint, no bridges */
		break;
	case PCI_CAP_PTR:
		dword = dev->ncaps > 0 ? dev->caps[0].offset : 0;
		break;
	case PCI_INTERRUPT:
		/* No interrupt routing yet: IRQ line 0xFF means "none", which is
		 * exactly what a polling driver expects to see. */
		dword = 0x0000FF00u;
		break;
	default:
		if (off >= PCI_BAR_BASE && off < PCI_BAR_BASE + 4 * PCI_MAX_BAR) {
			int probing;

			dword = bar_read(dev, (off - PCI_BAR_BASE) / 4,
					 &probing);
			break;
		}
		dword = pci_cap_read(dev, (unsigned)(off & ~3u), 4);
		if (dev->config_read != NULL) {
			uint32_t extra = dev->config_read(dev, off, 4);

			if (extra != 0)
				dword = extra;
		}
		break;
	}

	/* Byte/word extraction from the dword that contains `off`. */
	return dword >> (8 * (off & 3));
}

static void pci_config_write(struct pci_device *dev, uint8_t off, int size,
			     uint32_t value)
{
	if (off >= PCI_BAR_BASE && off < PCI_BAR_BASE + 4 * PCI_MAX_BAR &&
	    size == 4) {
		bar_write(dev, (off - PCI_BAR_BASE) / 4, value);
		return;
	}
	if (off == PCI_COMMAND && size == 2) {
		dev->command = (uint16_t)value;
		log_debug("pci: command register <- 0x%04x%s", dev->command,
			  (dev->command & 0x2) ? " (memory space on)" : "");
		return;
	}
	if (dev->config_write != NULL)
		dev->config_write(dev, off, value, size);
}

/* --------------------------------------------------------------- the ports */

static void pio_out(struct vm *vm, void *dev, uint16_t port, int width,
		    uint32_t value)
{
	struct pci_host *host = dev;
	uint32_t addr = value;
	unsigned slot, fn, reg;

	(void)vm;
	/* 0xCF8 is a 32-bit register, and `outw`/`outb` to it are legal: a guest
	 * may program the low half first. Ignoring those writes leaves the
	 * address register holding an older value, which a scan cannot tell
	 * apart from a bus that has nothing on it. */
	if (port != PCI_CONFIG_ADDR &&
	    (port < PCI_CONFIG_DATA || port >= PCI_CONFIG_DATA + 4)) {
		return;
	}
	if (port == PCI_CONFIG_ADDR) {
		host->addr_port = addr;
		return;
	}
	if (port < PCI_CONFIG_DATA || port >= PCI_CONFIG_DATA + 4)
		return;

	if (!(host->addr_port & 0x80000000u))
		return;                 /* config space disabled */
	slot = (host->addr_port >> 11) & 0x1F;
	fn = (host->addr_port >> 8) & 0x7;
	reg = (host->addr_port & 0xFC) + (port - PCI_CONFIG_DATA);
	if ((host->addr_port >> 16) & 0xFF)
		return;                 /* bus 0 only */
	if (fn != 0)
		return;                 /* one function per slot */
	{
		struct pci_device *d = pci_find(host, slot);

		if (d != NULL)
			pci_config_write(d, (uint8_t)reg, width, value);
	}
}

static uint32_t pio_in(struct vm *vm, void *dev, uint16_t port, int width)
{
	struct pci_host *host = dev;
	uint32_t addr = host->addr_port;
	unsigned slot, fn, reg;
	struct pci_device *d;
	uint32_t v;

	(void)vm;
	if (port < PCI_CONFIG_DATA || port >= PCI_CONFIG_DATA + 4)
		return (width == 1) ? 0xFF : (width == 2) ? 0xFFFF : 0xFFFFFFFFu;
	if (!(addr & 0x80000000u))
		return (width == 1) ? 0xFF : (width == 2) ? 0xFFFF : 0xFFFFFFFFu;

	slot = (addr >> 11) & 0x1F;
	fn = (addr >> 8) & 0x7;
	reg = (addr & 0xFC) + (port - PCI_CONFIG_DATA);

	/* Absent devices read as all ones: that is how every driver probes. */
	d = ((addr >> 16) & 0xFF) == 0 && fn == 0 ? pci_find(host, slot) : NULL;
	if (d == NULL)
		return (width == 1) ? 0xFF : (width == 2) ? 0xFFFF : 0xFFFFFFFFu;

	v = pci_config_read(d, (uint8_t)reg, width);
	if (width == 1)
		return v & 0xFF;
	if (width == 2)
		return v & 0xFFFF;
	return v;
}

/*
 * MMIO routing for a function behind the bridge. The bus is walked on every
 * access rather than cached: a guest assigns BARs at run time, and a stale cache
 * would silently point at the old address.
 */
int pci_host_mmio(struct vm *vm, struct pci_host *host, uint64_t addr,
		  int width, int is_write, uint64_t value, uint32_t *result)
{
	int i;

	if (host == NULL)
		return 0;
	for (i = 0; i < PCI_HOST_SLOTS; i++) {
		struct pci_device *d = host->slots[i];
		struct pci_bar *b;
		uint64_t base;

		if (d == NULL || d->mmio_ops == NULL)
			continue;
		if (d->mmio_bar < 0 || d->mmio_bar >= PCI_MAX_BAR)
			continue;
		if (!(d->command & 0x2))        /* memory space disabled */
			continue;
		b = &d->bars[d->mmio_bar];
		base = b->base;
		if (base == 0 || base == 0xFFFFFFF0u)
			continue;               /* not assigned by the guest */
		if (addr < base || addr >= base + b->size)
			continue;

		/*
		 * Tell the device where its window is before routing to it: the
		 * transport decodes register offsets from the address, and with
		 * two virtio functions on the bus each has its own base. Cheap
		 * enough to do per access, and impossible to go stale.
		 */
		if (d->mmio_ops->set_bar != NULL)
			d->mmio_ops->set_bar(d->mmio_data, base);

		if (is_write) {
			if (d->mmio_ops->mmio_write != NULL)
				d->mmio_ops->mmio_write(vm, d->mmio_data,
							addr, width,
							(uint32_t)value);
			return 1;
		}
		if (result != NULL) {
			*result = d->mmio_ops->mmio_read != NULL
				? d->mmio_ops->mmio_read(vm, d->mmio_data,
							 addr, width)
				: 0;
		}
		return 1;
	}
	return 0;
}

static void pci_host_bridge_setup(void)
{
	static int done;

	if (done)
		return;
	done = 1;
	memset(&pci_host_bridge, 0, sizeof(pci_host_bridge));
	pci_host_bridge.vendor_id = PCI_HOST_VENDOR;
	pci_host_bridge.device_id = PCI_HOST_DEVICE;
	pci_host_bridge.revision = 0x02;
	pci_host_bridge.class_code = 0x06;   /* bridge */
	pci_host_bridge.subclass = 0x00;     /* host bridge */
	pci_host_bridge.prog_if = 0x00;
}

static int pci_host_init_dev(struct vm *vm, void *dev)
{
	struct pci_host *host = dev;

	(void)vm;
	pci_host_init(host);
	/* Slot 0 is the bridge itself. A bus whose slot 0 is empty is a bus a
	 * firmware cannot attach bus 0 to -- see the comment in pci.h. */
	pci_host_bridge_setup();
	if (pci_host_add(host, 0, &pci_host_bridge) < 0)
		return -1;
	log_info("pci: config mechanism #1 on 0x%03x/0x%03x, bus 0, host "
		 "bridge %04x:%04x at 00:00.0",
		 PCI_CONFIG_ADDR, PCI_CONFIG_DATA, PCI_HOST_VENDOR,
		 PCI_HOST_DEVICE);
	return 0;
}

/*
 * 00:00.0 -- the host bridge function.
 *
 * Class 0x06/0x00 is "bridge, host": a firmware looks for exactly this when it
 * decides whether a bus has a root bridge behind it. header type 0 because this
 * is an endpoint as far as config space is concerned.
 */
struct pci_device pci_host_bridge;

const struct device_ops pci_host_ops = {
	.name = "pci-host",
	/* Config mechanism #1 owns 0xCF8..0xCFF and nothing else. Without this
	 * the bridge answered every port the guest read, including COM1's. */
	.pio_base = PCI_CONFIG_ADDR,
	.pio_count = 8,
	.init = pci_host_init_dev,
	.pio_out = pio_out,
	.pio_in = pio_in,
};
