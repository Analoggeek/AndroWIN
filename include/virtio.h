#ifndef VMMON_VIRTIO_H
#define VMMON_VIRTIO_H

#include <stdint.h>

#include "devices.h"
#include "pci.h"

/* 
 * virtio.h - the parts of virtio 1.0 that every device shares.
 *
 * WHY THIS EXISTS
 *   A virtio device is not one thing, it is three: a PCI function with a
 *   capability chain that says where its register regions are, a common-config
 *   register file whose only interesting state is "which queue are we talking
 *   about", and a split-ring transport (descriptor table, avail ring, used ring)
 *   that is identical for every device type. The block device and the input
 *   device differ only in what they do with a descriptor chain. Copying the
 *   transport into every device would mean fixing every transport bug twice,
 *   and the second copy would be the one that stays wrong.
 *
 * WHAT IS SHARED (here)
 *   * the BAR layout: common config at 0x00, notify page at 0x1000, device
 *     config at 0x2000, and the three vendor capabilities that describe them,
 *   * the common-config registers and the queue-address registers,
 *   * walking the avail ring and pushing completions onto the used ring,
 *   * bounds-checked access to guest RAM (the device is a bus master).
 *
 * WHAT IS NOT SHARED
 *   * what a descriptor chain means. That is the device: a block request is a
 *     header, a data buffer and a status byte; an input event is a single
 *     writable 8-byte buffer.
 *
 * WHY MODERN ONLY, AND WHY POLLING
 *   Legacy virtio (an I/O BAR and port-mapped registers) is deprecated and adds
 *   a second register layout for no benefit. Modern virtio puts everything in one
 *   MMIO BAR described by a vendor capability, which is what a current Linux or
 *   Windows driver expects. Interrupts need MSI-X or an IRQ router and neither
 *   exists in this VMM yet, so guests poll the used ring: a polling driver still
 *   exercises the hard part, the rings and the memory ordering between them.
 */

#define VIRTIO_PCI_VENDOR       0x1AF4
#define VIRTIO_PCI_CAP_VNDR     0x09     /* vendor-specific capability       */

#define VIRTIO_MMIO_SIZE        0x4000   /* BAR0: 16 KiB, as the spec allows */

/* Modern virtio PCI register offsets (all inside the BAR). */
#define VIRTIO_PCI_COMMON_DFSELECT   0x00
#define VIRTIO_PCI_COMMON_DF         0x04
#define VIRTIO_PCI_COMMON_GFSELECT   0x08
#define VIRTIO_PCI_COMMON_GF         0x0C
#define VIRTIO_PCI_COMMON_MSIX       0x10
#define VIRTIO_PCI_COMMON_NUMQ       0x12
#define VIRTIO_PCI_COMMON_STATUS     0x14
#define VIRTIO_PCI_COMMON_Q_SELECT   0x16
#define VIRTIO_PCI_COMMON_Q_SIZE     0x18
#define VIRTIO_PCI_COMMON_Q_MSIX     0x1A
#define VIRTIO_PCI_COMMON_Q_ENABLE   0x1C
#define VIRTIO_PCI_COMMON_Q_NOFF     0x1E
#define VIRTIO_PCI_COMMON_Q_DESC     0x20
#define VIRTIO_PCI_COMMON_Q_AVAIL    0x28
#define VIRTIO_PCI_COMMON_Q_USED     0x30
#define VIRTIO_PCI_COMMON_VERSION    0x34   /* virtio 1.0 shared-memory layout */
#define VIRTIO_PCI_COMMON_Q_NOTIFY   0x50

/*
 * The BAR is not one flat register file: it holds three separate regions, and
 * each one gets its own vendor capability so a driver can find it without
 * hard-coded offsets. Keeping them apart is what makes the layout "modern".
 */
#define VIRTIO_PCI_CAP_COMMON   1
#define VIRTIO_PCI_CAP_NOTIFY   2
#define VIRTIO_PCI_CAP_DEVICE   4

#define VIRTIO_CFG_COMMON_OFF   0x0000   /* queue/config registers          */
#define VIRTIO_CFG_COMMON_LEN   0x0100
#define VIRTIO_CFG_NOTIFY_OFF   0x1000   /* doorbell page: write queue idx  */
#define VIRTIO_CFG_NOTIFY_LEN   0x1000
#define VIRTIO_CFG_DEVICE_OFF   0x2000   /* capacity, input config, ...     */
#define VIRTIO_CFG_DEVICE_LEN   0x0100
#define VIRTIO_INPUT_CFG_STRING 0x02   /* select a string: SIZE, then STRING */

#define VIRTIO_STATUS_ACK       0x01
#define VIRTIO_STATUS_DRIVER    0x02
#define VIRTIO_STATUS_DRIVER_OK 0x04
#define VIRTIO_STATUS_FAILED    0x80

#define VIRTQ_SIZE          8
#define VIRTQ_DESC_F_NEXT   0x1
/*
 * handle_chain() sentinel: "not now, leave the chain queued". Distinct from 0,
 * which means "completed, zero bytes written" -- a device that finished work
 * with nothing to show for it must still release the buffer.
 */
#define VIRTIO_CHAIN_RETAIN 0xFFFFFFFFu

#define VIRTQ_DESC_F_WRITE  0x2

/* Feature bit every modern driver must see, or it refuses the device. */
#define VIRTIO_F_VERSION_1  32

struct vm;

/* ------------------------------------------------------------ guest RAM */
/* The device is a bus master: it reads and writes guest memory. Every helper
 * below is bounds-checked, and an out-of-range access reads zeros / drops the
 * write. A device that faulted the host on a bad guest address would turn a
 * guest bug into a VMM crash. */
uint32_t virtio_guest_rd32(struct vm *vm, uint64_t gpa);
uint16_t virtio_guest_rd16(struct vm *vm, uint64_t gpa);
void     virtio_guest_wr32(struct vm *vm, uint64_t gpa, uint32_t v);
void     virtio_guest_wr16(struct vm *vm, uint64_t gpa, uint16_t v);
void     virtio_guest_wr8(struct vm *vm, uint64_t gpa, uint8_t v);
void     virtio_guest_read(struct vm *vm, void *dst, uint64_t gpa, size_t len);
void     virtio_guest_write(struct vm *vm, uint64_t gpa, const void *src,
			    size_t len);

/* ---------------------------------------------------------- descriptor */
struct virtio_desc {
	uint64_t addr;
	uint32_t len;
	uint16_t flags;
	uint16_t next;
};

/* Read one descriptor out of the table a guest published. */
void virtio_get_desc(struct vm *vm, uint64_t desc_addr, int i,
		     struct virtio_desc *d);

/* ---------------------------------------------------------------- queue */
/*
 * One virtqueue. The addresses are guest-physical because the guest decides
 * where its rings live; the device finds them by reading guest memory, which is
 * exactly what a real bus-mastering device does.
 */
struct virtio_queue {
	uint16_t size;          /* entries, from Q_SIZE (power of two)          */
	uint16_t enable;        /* Q_ENABLE: the guest finished setting it up   */
	uint64_t desc_addr;
	uint64_t avail_addr;
	uint64_t used_addr;
	uint64_t notify_addr;
	uint16_t last_avail;    /* next avail-ring slot this device will consume */
	uint32_t completions;
};

/*
 * A virtio device. `ops` is the device type's half of the protocol; everything
 * else is the transport and is implemented once, in virtio.c.
 */
struct virtio_dev {
	/* Transport state. */
	uint8_t  status;
	uint8_t  dfselect;
	uint8_t  gfselect;
	uint16_t q_select;      /* which queue the config registers refer to    */
	int      nqueues;
	struct virtio_queue q[2];

	/*
	 * The BAR address the guest assigned. The transport needs it to turn the
	 * absolute MMIO address it was called with back into a register offset.
	 * It is written by the PCI bridge when the guest programs the BAR --
	 * with two functions on the bus, "the BAR is at 0xFE000000" is no
	 * longer a safe assumption.
	 */
	uint64_t bar_base;

	/* Device type. */
	const struct virtio_dev_ops *ops;
	void *priv;
};

struct virtio_dev_ops {
	const char *name;

	/* Device-specific feature bits for feature page 0. */
	uint64_t features;

	/* A descriptor chain was made available. Return the number of bytes the
	 * device wrote (used for the used-ring length field). The transport
	 * pushes the completion, so the device only does the work.
	 *
	 * Return VIRTIO_CHAIN_RETAIN instead to leave the chain alone: it stays
	 * owned by the guest, no used-ring entry is written, and last_avail is
	 * not advanced. An input device needs this the moment it has nothing to
	 * report -- a driver that queued buffers before any key exists must not
	 * have them completed empty, or its poll loop sees four answers that
	 * carry no events. */
	uint32_t (*handle_chain)(struct vm *vm, struct virtio_dev *vdev,
				 struct virtio_queue *vq, uint16_t head);

	/*
	 * Device config space is a byte-addressable region, exactly as the spec
	 * describes it, so the device reports one byte and the transport
	 * assembles whatever width the guest asked for. A driver is free to read
	 * a 16-bit ID field with one 16-bit access or two 8-bit ones, and both
	 * have to work; a byte accessor is the only shape that gives both for
	 * free.
	 */
	uint8_t (*config_byte)(struct virtio_dev *vdev, uint64_t off);

	/*
	 * Device config space write. Most device configs are read-only (a disk's
	 * capacity), but virtio-input's select/subsel registers live there, so the
	 * transport has to be able to forward writes it cannot interpret itself.
	 */
	void (*config_write)(struct virtio_dev *vdev, uint64_t off,
			     uint32_t value);

	/* Called when the guest writes the status register. */
	void (*status_changed)(struct vm *vm, struct virtio_dev *vdev);

	/* Called when the guest enables a queue. */
	void (*queue_enabled)(struct vm *vm, struct virtio_dev *vdev,
			      struct virtio_queue *vq);

	/* Called on teardown. */
	void (*destroy)(struct vm *vm, struct virtio_dev *vdev);
};

void virtio_dev_init(struct virtio_dev *vdev, const struct virtio_dev_ops *ops,
		     void *priv, int nqueues);

/*
 * Serve one MMIO access inside the BAR. Returns the value the guest should see
 * for a read (0 for a write). Every device's mmio_read/mmio_write is a call to
 * this; the transport does the rest.
 */
uint32_t virtio_mmio_read(struct vm *vm, struct virtio_dev *vdev,
			  uint64_t addr, int width);
void virtio_mmio_write(struct vm *vm, struct virtio_dev *vdev, uint64_t addr,
		       int width, uint32_t value);

/*
 * Fill in a PCI function for this device: vendor/device IDs, class, the three
 * capability bodies, and a BAR of VIRTIO_MMIO_SIZE. `class_code`, `subclass` and
 * `device_id` come from the device type.
 */
void virtio_pci_device(struct virtio_dev *vdev, struct pci_device *pci,
		       uint16_t device_id, uint8_t class_code, uint8_t subclass);

/*
 * Called by the bridge when the guest assigns the BAR, so the transport can
 * decode addresses that arrive from now on.
 */
void virtio_set_bar(struct virtio_dev *vdev, uint64_t base);

#endif /* VMMON_VIRTIO_H */
