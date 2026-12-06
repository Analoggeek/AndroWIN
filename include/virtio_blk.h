#ifndef VMMON_VIRTIO_BLK_H
#define VMMON_VIRTIO_BLK_H

#include <stdint.h>

#include "devices.h"
#include "virtio.h"

/*
 * virtio_blk.h - a virtio 1.0 block device (modern interface, no legacy BAR).
 *
 * WHY VIRTIO AND NOT ATA
 *   Windows 11 needs virtio (viostor) or NVMe; ATA is on its way out and would be
 *   work thrown away. Getting the split-ring protocol right now means the storage
 *   layer is done for every later milestone, including the Windows boot.
 *
 * WHAT IS THE DEVICE AND WHAT IS THE TRANSPORT
 *   The registers, the rings and the capability chain are in virtio.c and are
 *   shared with virtio-input: they are identical for every virtio device. This
 *   file is only the part that is a *block* device -- what a request means:
 *
 *     [0] request header (16 bytes, readable by the device: type/LBA)
 *     [1] data buffer, one or more sectors (device writes on read, reads on write)
 *     [2] status byte (device writes 0/1/2)
 *
 *   A chain that is not that shape is refused with an error status instead of
 *   being half-executed: a driver bug must not turn into the device reading
 *   memory the guest never offered.
 *
 * WHAT THE GUEST SEES
 *   PCI 1af4:1042 (virtio block, modern), BAR0 = 16 KiB of registers, one
 *   virtqueue of 8 entries, capacity in device config space, and a BLK_GET_ID
 *   response a driver can read before it trusts the disk.
 */

#define VIRTIO_PCI_DEV_BLK      0x1042   /* modern (non-transitional) block */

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
	/* Transport state: the shared half of the device. */
	struct virtio_dev vdev;
	uint32_t requests;        /* for the trace and the acceptance test   */
	uint32_t bad_requests;

	/* The disk. The backing store is the guest's own boot image, so it is
	 * read-only until there is a separate writable overlay. */
	const uint8_t *disk;      /* host copy of the image                  */
	uint64_t disk_bytes;      /* real file size; the last sector may be
				   * part of a sector, so reads zero-pad
				   * the tail                                */
	uint64_t disk_size;       /* rounded up to a whole sector            */
	uint32_t capacity;        /* in 512-byte sectors, as config space says */
};

/* Initialise the device half; call virtio_blk_pci_device() next. */
void virtio_blk_init(struct virtio_blk *vb, const uint8_t *disk,
		     uint64_t disk_size);

/* The PCI function this device presents. Call pci_host_add() with it. */
void virtio_blk_pci_device(struct virtio_blk *vb, struct pci_device *pci);

/* The device_ops the VM registers so its BAR can be reached. */
extern const struct device_ops virtio_blk_ops;

#endif /* VMMON_VIRTIO_BLK_H */
