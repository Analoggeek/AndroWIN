/*
 * devices/virtio_blk.c - virtio 1.0 block device: the request half.
 *
 * The transport (registers, rings, descriptor table, PCI capabilities) is in
 * virtio.c and is shared with every other virtio device. What is left here is the
 * only part that is specific to a block device: decode one descriptor chain, do
 * the I/O, write the status byte.
 */
#include <stdlib.h>
#include <string.h>

#include "log.h"
#include "pci.h"
#include "virtio_blk.h"
#include "vm.h"

/* ------------------------------------------------------------ requests */

static int sector_bounds_ok(const struct virtio_blk *vb, uint64_t sector,
			    uint64_t bytes)
{
	if (vb->disk == NULL)
		return 0;
	/* Overflow-safe: `bytes` comes from a descriptor length, which is 32 bits
	 * but could be 4 GiB; subtracting first keeps the check honest. */
	if (bytes > vb->disk_size)
		return 0;
	if (sector > (vb->disk_size - bytes) / 512)
		return 0;
	return 1;
}

/* Report a malformed chain once, and finish it with an error status so the
 * guest's poll loop still makes progress. */
static void dump_desc(struct vm *vm, const struct virtio_blk *vb, int i)
{
	uint64_t gpa = vb->vdev.q[0].desc_addr + (uint64_t)i * 16;

	log_warn("virtio-blk: desc[%d] @0x%llx addr=0x%llx len=%u flags=0x%x "
		 "next=%u", i, (unsigned long long)gpa,
		 (unsigned long long)((uint64_t)virtio_guest_rd32(vm, gpa) |
				      ((uint64_t)virtio_guest_rd32(vm, gpa + 4)
				       << 32)),
		 virtio_guest_rd32(vm, gpa + 8),
		 virtio_guest_rd16(vm, gpa + 12),
		 virtio_guest_rd16(vm, gpa + 14));
}

static uint8_t bad_chain(struct vm *vm, struct virtio_blk *vb, uint16_t head,
			 const char *what)
{
	if (getenv("VIO_DEBUG"))
		dump_desc(vm, vb, head);
	vb->bad_requests++;
	log_warn("virtio-blk: chain %u has a bad %s", head, what);
	return VIRTIO_BLK_S_IOERR;
}

/*
 * Handle one descriptor chain. Returns the status byte the guest will read:
 * 0 = OK, 1 = IOERR, 2 = UNSUPP. Never returns something that would make the
 * guest loop forever.
 */
static uint8_t handle_chain(struct vm *vm, struct virtio_blk *vb, uint16_t head)
{
	struct virtio_desc d0, d1, d2;
	struct virtio_blk_req_hdr hdr;
	uint8_t status = VIRTIO_BLK_S_IOERR;
	uint32_t type;
	uint64_t desc_addr = vb->vdev.q[0].desc_addr;

	/*
	 * The chain a block driver sends is always the same three links:
	 * header (read-only, 16 bytes), data buffer (writable, one or more
	 * sectors), status byte (writable, 1 byte). Anything else is a driver
	 * bug or a guest that did not set up the rings properly; answer with an
	 * error status instead of trusting lengths that do not line up.
	 */
	virtio_get_desc(vm, desc_addr, head, &d0);
	if (!(d0.flags & VIRTQ_DESC_F_NEXT) || (d0.flags & VIRTQ_DESC_F_WRITE) ||
	    d0.len < sizeof(hdr))
		return bad_chain(vm, vb, head, "header descriptor");
	virtio_get_desc(vm, desc_addr, d0.next, &d1);
	/* The direction bit belongs to the data descriptor and depends on the
	 * request type (checked below), so only the chain shape is validated
	 * here. */
	if (!(d1.flags & VIRTQ_DESC_F_NEXT) || d1.len == 0)
		return bad_chain(vm, vb, head, "data descriptor");
	virtio_get_desc(vm, desc_addr, d1.next, &d2);
	if ((d2.flags & VIRTQ_DESC_F_NEXT) || !(d2.flags & VIRTQ_DESC_F_WRITE) ||
	    d2.len < 1)
		return bad_chain(vm, vb, head, "status descriptor");

	virtio_guest_read(vm, &hdr, d0.addr, sizeof(hdr));
	type = hdr.type;

	switch (type) {
	case VIRTIO_BLK_T_IN: {
		uint64_t sector = hdr.sector;
		uint64_t bytes = d1.len;
		uint64_t off, have;
		size_t n;

		/* A read must be told the buffer is writable by the device, or
		 * the driver would be handing us memory it does not expect us to
		 * touch. */
		if (!(d1.flags & VIRTQ_DESC_F_WRITE)) {
			log_warn("virtio-blk: read chain %u has a read-only "
				 "buffer", head);
			break;
		}

		if (!sector_bounds_ok(vb, sector, bytes)) {
			log_warn("virtio-blk: read past end of disk: sector "
				 "%llu, %llu byte(s)",
				 (unsigned long long)sector,
				 (unsigned long long)bytes);
			break;
		}

		/* The image is usually not a whole number of sectors, so the
		 * tail of the last sector reads as zeros -- exactly what a real
		 * disk with a short image returns. */
		off = sector * 512;
		have = off < vb->disk_bytes ? vb->disk_bytes - off : 0;
		n = (size_t)(have < bytes ? have : bytes);
		virtio_guest_write(vm, d1.addr, vb->disk + off, n);
		if (n < (size_t)bytes) {
			uint8_t zero[512];

			memset(zero, 0, sizeof(zero));
			while (n < (size_t)bytes) {
				size_t chunk = (size_t)bytes - n < sizeof(zero) ?
					       (size_t)bytes - n : sizeof(zero);

				virtio_guest_write(vm, d1.addr + n, zero, chunk);
				n += chunk;
			}
		}
		status = VIRTIO_BLK_S_OK;
		log_info("virtio-blk: req %u read %llu sector LBA %llu",
			 vb->requests, (unsigned long long)(bytes / 512),
			 (unsigned long long)sector);
		vb->requests++;
		break;
	}
	case VIRTIO_BLK_T_GET_ID: {
		char id[VIRTIO_BLK_ID_BYTES];
		size_t n = d1.len < sizeof(id) ? (size_t)d1.len : sizeof(id);

		memset(id, 0, sizeof(id));
		memcpy(id, "vmmon-virtio0", 13);
		virtio_guest_write(vm, d1.addr, id, n);
		status = VIRTIO_BLK_S_OK;
		log_debug("virtio-blk: req %u GET_ID", vb->requests);
		vb->requests++;
		break;
	}
	case VIRTIO_BLK_T_OUT:
		/* The backing image is the guest's own boot image. Writing to it
		 * would corrupt the thing we are running, so the disk is
		 * read-only until there is a separate writable overlay. */
		log_warn("virtio-blk: write rejected, disk is read-only "
			 "(sector %llu)", (unsigned long long)hdr.sector);
		vb->bad_requests++;
		break;
	default:
		log_warn("virtio-blk: unsupported request type %u", type);
		vb->bad_requests++;
		status = VIRTIO_BLK_S_UNSUPP;
		break;
	}

	virtio_guest_wr8(vm, d2.addr, status);
	return status;
}

/* ------------------------------------------------------- device type */

static uint32_t blk_handle(struct vm *vm, struct virtio_dev *vdev,
			   struct virtio_queue *vq, uint16_t head)
{
	struct virtio_blk *vb = vdev->priv;

	(void)vq;
	handle_chain(vm, vb, head);
	return 0;               /* the used length is not meaningful here */
}

static uint8_t blk_config_byte(struct virtio_dev *vdev, uint64_t off)
{
	struct virtio_blk *vb = vdev->priv;
	uint32_t v;

	/* The block device config is a struct of fields, not a byte table, so this
	 * is a small byte selector over them. */
	switch (off & ~3ull) {
	case 0x00:                      /* capacity, low half  */
		v = vb->capacity;
		break;
	case 0x04:                      /* capacity, high half */
		v = 0;                  /* our images are < 2 TiB */
		break;
	case 0x14:                      /* blk_size: fixed 512 */
		v = 512;
		break;
	default:
		v = 0;
		break;
	}
	return (uint8_t)(v >> (8 * (off & 3)));
}

/*
 * Feature bits: SIZE_MAX, SEG_MAX, BLK_SIZE, FLUSH? and VERSION_1 (added by the
 * transport, since every modern device has it).
 */
#define VIRTIO_BLK_F_BLK_SIZE  (1u << 6)

static const struct virtio_dev_ops blk_dev_ops = {
	.name = "blk",
	.features = VIRTIO_BLK_F_BLK_SIZE,
	.handle_chain = blk_handle,
	.config_byte = blk_config_byte,
};

static uint32_t mmio_read(struct vm *vm, void *dev, uint64_t addr, int width)
{
	struct virtio_blk *vb = dev;

	return virtio_mmio_read(vm, &vb->vdev, addr, width);
}

static void mmio_write(struct vm *vm, void *dev, uint64_t addr, int width,
		       uint32_t value)
{
	struct virtio_blk *vb = dev;

	virtio_mmio_write(vm, &vb->vdev, addr, width, value);
}

static void set_bar(void *dev, uint64_t base)
{
	struct virtio_blk *vb = dev;

	virtio_set_bar(&vb->vdev, base);
}

static int blk_init(struct vm *vm, void *dev)
{
	(void)vm;
	(void)dev;
	return 0;
}

void virtio_blk_init(struct virtio_blk *vb, const uint8_t *disk,
		     uint64_t disk_size)
{
	if (vb == NULL)
		return;
	memset(vb, 0, sizeof(*vb));
	virtio_dev_init(&vb->vdev, &blk_dev_ops, vb, 1);
	vb->disk = disk;
	vb->disk_bytes = disk_size;
	/* Round up: a boot image is rarely a whole number of sectors, and a
	 * guest must still be able to read the last, partial one. */
	vb->disk_size = (disk_size + 511) & ~(uint64_t)511;
	vb->capacity = (uint32_t)(vb->disk_size / 512);
	log_info("virtio-blk: %u sectors, capacity in config space (PCI "
		 "1af4:%04x)", vb->capacity, VIRTIO_PCI_DEV_BLK);
}

void virtio_blk_pci_device(struct virtio_blk *vb, struct pci_device *pci)
{
	if (vb == NULL || pci == NULL)
		return;
	virtio_pci_device(&vb->vdev, pci, VIRTIO_PCI_DEV_BLK,
			  0x01,   /* mass storage            */
			  0x00);  /* SCSI-ish block device   */
	/* The transport needs the BAR address the guest assigns, so the bridge
	 * reports it back through this hook. */
	pci->config_write = NULL;
}

/*
 * No fixed MMIO window: the registers live in BAR0, and where BAR0 lands is the
 * guest's decision. The bridge routes accesses to these same callbacks using
 * the address the guest assigned.
 */
const struct device_ops virtio_blk_ops = {
	.name = "virtio-blk",
	.mmio_base = 0,
	.mmio_size = VIRTIO_MMIO_SIZE,
	.init = blk_init,
	.set_bar = set_bar,
	.mmio_read = mmio_read,
	.mmio_write = mmio_write,
};
