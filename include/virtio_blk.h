#ifndef VMMON_VIRTIO_BLK_H
#define VMMON_VIRTIO_BLK_H

#include <stdint.h>

#include "devices.h"

/*
 * virtio_blk.h - a virtio 1.0 block device (modern interface, no legacy BAR).
 *
 * WHY VIRTIO AND NOT ATA
 *   Windows 11 needs virtio (viostor) or NVMe; ATA is on its way out and would be
 *   work thrown away. Getting the split-ring protocol right now means the storage
 *   layer is done for every later milestone, including the Windows boot.
 *
 * WHY MODERN-ONLY, AND WHY POLLING
 *   Legacy virtio (I/O BAR, port-based) is deprecated and adds a second register
 *   layout. Modern virtio puts everything in one MMIO BAR, described by a
 *   vendor-specific PCI capability. This milestone uses that layout and lets the
 *   guest poll the used ring instead of taking an interrupt: the interrupt path
 *   needs MSI-X or an IRQ router, and neither exists yet. A polling driver still
 *   exercises the hard part -- descriptor chains, the avail/used rings, and the
 *   memory barriers between them.
 *
 * WHAT THE GUEST SEES
 *   PCI 1af4:1042 (virtio block, modern), BAR0 = 16 KiB of registers,
 *   one virtqueue of 8 entries, capacity in device config space, and a
 *   BLK_GET_ID response that a driver can read before it trusts the disk.
 *
 * THE REQUEST PATH (guest -> host)
 *   1. Guest puts a 3-descriptor chain in the descriptor table:
 *        [0] request header (16 bytes, host-read)
 *        [1] data buffer, one sector or more (host-write or host-read)
 *        [2] status byte (host-write)
 *   2. Guest writes the chain head index into the avail ring and bumps avail.idx.
 *   3. Guest writes the queue index anywhere in the notify page (BAR0+0x1000):
 *      writing the doorbell is the request, the value says which queue it is.
 *   4. We copy the result out, push an entry onto the used ring, and bump
 *      used.idx. The guest sees its request complete on the next poll.
 */

#define VIRTIO_PCI_VENDOR       0x1AF4
#define VIRTIO_PCI_DEV_BLK      0x1042   /* modern (non-transitional) block */
#define VIRTIO_PCI_CAP_VNDR     0x09     /* vendor-specific capability       */

#define VIRTIO_MMIO_SIZE        0x4000   /* BAR0: 16 KiB, as the spec allows */
#define VIRTIO_MMIO_PCI_BAR0_BASE 0xFE000000ull  /* fixed, above RAM and the
						  * framebuffer: no MMIO
						  * hole to negotiate yet  */

/* Modern virtio PCI register offsets (all inside BAR0). */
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
#define VIRTIO_CFG_DEVICE_OFF   0x2000   /* capacity, blk_size, ...         */
#define VIRTIO_CFG_DEVICE_LEN   0x0100

#define VIRTIO_STATUS_ACK       0x01
#define VIRTIO_STATUS_DRIVER    0x02
#define VIRTIO_STATUS_DRIVER_OK 0x04
#define VIRTIO_STATUS_FAILED    0x80

#define VIRTQ_SIZE      8
#define VIRTQ_DESC_F_NEXT  0x1
#define VIRTQ_DESC_F_WRITE 0x2

/* On-disk request layout from the virtio spec. */
struct virtio_blk_req_hdr {
	uint32_t type;      /* 0 = in (read from disk), 1 = out (write) */
	uint32_t reserved;
	uint64_t sector;    /* 512-byte LBA */
};

#define VIRTIO_BLK_S_OK       0
#define VIRTIO_BLK_S_IOERR    1
#define VIRTIO_BLK_S_UNSUPP   2

#define VIRTIO_BLK_T_IN       0
#define VIRTIO_BLK_T_OUT      1
#define VIRTIO_BLK_T_GET_ID   8
#define VIRTIO_BLK_ID_BYTES   20

struct virtio_blk {
	const uint8_t *disk;      /* host copy of the image                    */
	uint64_t disk_bytes;      /* real file size; the last sector may be part
				   * of a sector, so reads zero-pad the tail    */
	uint64_t disk_size;       /* rounded up to a whole sector              */
	uint32_t capacity;        /* in 512-byte sectors, as config space says */

	uint8_t status;
	uint8_t dfselect;
	uint8_t gfselect;
	uint16_t q_select;
	uint16_t q_enable;

	/* One queue, but the addresses are guest-physical: the host reads guest
	 * RAM through the VM, so a descriptor lives in guest memory by design. */
	uint64_t desc_addr;
	uint64_t avail_addr;
	uint64_t used_addr;
	uint64_t notify_addr;

	uint16_t last_avail;      /* next avail-ring slot we will consume       */
	uint32_t requests;        /* for the trace and the acceptance test      */
	uint32_t bad_requests;
};

void virtio_blk_init(struct virtio_blk *vb, const uint8_t *disk,
		     uint64_t disk_size);

/* The PCI function this device presents. Call pci_host_add() with it. */
void virtio_blk_pci_device(struct virtio_blk *vb, struct pci_device *pci);

/* device_ops for the MMIO BAR. `data` is a struct virtio_blk *. The BAR address
 * is not fixed: pci_host_mmio() passes the guest-assigned address through. */
extern const struct device_ops virtio_blk_ops;

#endif /* VMMON_VIRTIO_BLK_H */
