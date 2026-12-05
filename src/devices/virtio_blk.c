/*
 * devices/virtio_blk.c - virtio 1.0 block device, modern interface, polling.
 *
 * The device is small; the protocol is not. This file exists to make the
 * protocol readable: registers first, then the descriptor/ring walk, then the
 * request handlers. Everywhere the spec has a memory barrier, there is a comment
 * explaining why the guest must have made its writes visible before it rings the
 * doorbell -- getting that wrong is the classic "works on my laptop" virtio bug.
 */
#include <stdlib.h>
#include <string.h>

#include "log.h"
#include "pci.h"
#include "virtio_blk.h"
#include "vm.h"

/* Descriptor entry: 16 bytes, little endian, in guest RAM. */
#define DESC_SIZE 16
#define AVAIL_HDR  4      /* flags(2) + idx(2)                            */
#define USED_HDR   4      /* flags(2) + idx(2)                            */

#define VIRTIO_BLK_F_SIZE_MAX  1
#define VIRTIO_BLK_F_SEG_MAX   1

/* Guest RAM helpers. The device is a bus master: it reads guest memory. */
static uint32_t rd32(struct vm *vm, uint64_t gpa)
{
	const uint8_t *p;

	if (vm == NULL || vm->ram == NULL || gpa + 4 > vm->ram_size)
		return 0;
	p = (const uint8_t *)vm->ram + gpa;
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
	       ((uint32_t)p[3] << 24);
}

static uint16_t rd16(struct vm *vm, uint64_t gpa)
{
	const uint8_t *p;

	if (vm == NULL || vm->ram == NULL || gpa + 2 > vm->ram_size)
		return 0;
	p = (const uint8_t *)vm->ram + gpa;
	return (uint16_t)(p[0] | (p[1] << 8));
}

static void wr32(struct vm *vm, uint64_t gpa, uint32_t v)
{
	uint8_t *p;

	if (vm == NULL || vm->ram == NULL || gpa + 4 > vm->ram_size)
		return;
	p = (uint8_t *)vm->ram + gpa;
	p[0] = (uint8_t)v;
	p[1] = (uint8_t)(v >> 8);
	p[2] = (uint8_t)(v >> 16);
	p[3] = (uint8_t)(v >> 24);
}

static void wr16(struct vm *vm, uint64_t gpa, uint16_t v)
{
	uint8_t *p;

	if (vm == NULL || vm->ram == NULL || gpa + 2 > vm->ram_size)
		return;
	p = (uint8_t *)vm->ram + gpa;
	p[0] = (uint8_t)v;
	p[1] = (uint8_t)(v >> 8);
}

static void wr8(struct vm *vm, uint64_t gpa, uint8_t v)
{
	uint8_t *p;

	if (vm == NULL || vm->ram == NULL || gpa + 1 > vm->ram_size)
		return;
	p = (uint8_t *)vm->ram + gpa;
	p[0] = v;
}

/* Copy guest -> host and host -> guest through the same bounds-checked path. */
static void copy_from_guest(struct vm *vm, void *dst, uint64_t gpa, size_t len)
{
	uint8_t *d = dst;
	size_t i;

	for (i = 0; i < len; i++)
		d[i] = 0;
	if (vm == NULL || vm->ram == NULL || gpa + len > vm->ram_size)
		return;
	memcpy(d, (const uint8_t *)vm->ram + gpa, len);
}

static void copy_to_guest(struct vm *vm, uint64_t gpa, const void *src,
			  size_t len)
{
	if (vm == NULL || vm->ram == NULL || gpa + len > vm->ram_size)
		return;
	memcpy((uint8_t *)vm->ram + gpa, src, len);
}

/* --------------------------------------------------------- descriptors */

struct desc {
	uint64_t addr;
	uint32_t len;
	uint16_t flags;
	uint16_t next;
};

/* Report a malformed chain once, and finish it with an error status so the
 * guest's poll loop still makes progress. */
static void dump_desc(struct vm *vm, struct virtio_blk *vb, int i)
{
	uint64_t gpa = vb->desc_addr + (uint64_t)i * DESC_SIZE;

	log_warn("virtio-blk: desc[%d] @0x%llx addr=0x%llx len=%u flags=0x%x "
		 "next=%u", i, (unsigned long long)gpa,
		 (unsigned long long)((uint64_t)rd32(vm, gpa) |
				      ((uint64_t)rd32(vm, gpa + 4) << 32)),
		 rd32(vm, gpa + 8), rd16(vm, gpa + 12), rd16(vm, gpa + 14));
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

static void get_desc(struct vm *vm, const struct virtio_blk *vb, int i,
		     struct desc *d)
{
	uint64_t gpa = vb->desc_addr + (uint64_t)i * DESC_SIZE;

	d->addr = (uint64_t)rd32(vm, gpa) |
		  ((uint64_t)rd32(vm, gpa + 4) << 32);
	d->len = rd32(vm, gpa + 8);
	d->flags = rd16(vm, gpa + 12);
	d->next = rd16(vm, gpa + 14);
}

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

/*
 * Handle one descriptor chain. Returns the status byte the guest will read:
 * 0 = OK, 1 = IOERR, 2 = UNSUPP. Never returns something that would make the
 * guest loop forever.
 */
static uint8_t handle_chain(struct vm *vm, struct virtio_blk *vb, uint16_t head)
{
	struct desc d0, d1, d2;
	struct virtio_blk_req_hdr hdr;
	uint8_t status = VIRTIO_BLK_S_IOERR;
	uint32_t type;

	/*
	 * The chain a block driver sends is always the same three links:
	 * header (read-only, 16 bytes), data buffer (writable, one or more
	 * sectors), status byte (writable, 1 byte). Anything else is a driver
	 * bug or a guest that did not set up the rings properly; answer with an
	 * error status instead of trusting lengths that do not line up.
	 */
	get_desc(vm, vb, head, &d0);
	if (!(d0.flags & VIRTQ_DESC_F_NEXT) || (d0.flags & VIRTQ_DESC_F_WRITE) ||
	    d0.len < sizeof(hdr))
		return bad_chain(vm, vb, head, "header descriptor");
	get_desc(vm, vb, d0.next, &d1);
	/* The direction bit belongs to the data descriptor and depends on the
	 * request type (checked below), so only the chain shape is validated
	 * here. */
	if (!(d1.flags & VIRTQ_DESC_F_NEXT) || d1.len == 0)
		return bad_chain(vm, vb, head, "data descriptor");
	get_desc(vm, vb, d1.next, &d2);
	if ((d2.flags & VIRTQ_DESC_F_NEXT) || !(d2.flags & VIRTQ_DESC_F_WRITE) ||
	    d2.len < 1)
		return bad_chain(vm, vb, head, "status descriptor");

	copy_from_guest(vm, &hdr, d0.addr, sizeof(hdr));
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
		copy_to_guest(vm, d1.addr, vb->disk + off, n);
		if (n < (size_t)bytes) {
			uint8_t zero[512];

			memset(zero, 0, sizeof(zero));
			while (n < (size_t)bytes) {
				size_t chunk = (size_t)bytes - n < sizeof(zero) ?
					       (size_t)bytes - n : sizeof(zero);

				copy_to_guest(vm, d1.addr + n, zero, chunk);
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
		copy_to_guest(vm, d1.addr, id, n);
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

	wr8(vm, d2.addr, status);
	return status;
}


/*
 * Push a completion onto the used ring. The order matters: fill used->ring[]
 * first, then bump used->idx. A guest that sees the new idx must find the entry
 * already there -- that is the whole point of the used ring.
 */
static void push_used(struct vm *vm, struct virtio_blk *vb, uint16_t head,
		      uint32_t len)
{
	uint16_t idx = rd16(vm, vb->used_addr + 2);
	uint64_t slot = vb->used_addr + USED_HDR +
			(uint64_t)(idx % VIRTQ_SIZE) * 8;

	wr32(vm, slot, head);
	wr32(vm, slot + 4, len);
	wr16(vm, vb->used_addr + 2, (uint16_t)(idx + 1));
}

/*
 * Consume every chain the guest has made available. Called on a doorbell write,
 * and also on any MMIO read of the queue: a polling driver reads the used ring
 * directly, but a driver that polls by re-notifying is equally valid.
 */
static void process_avail(struct vm *vm, struct virtio_blk *vb)
{
	uint16_t avail_idx;
	int guard = 0;

	if (getenv("VIO_DEBUG"))
		log_debug("virtio-blk: process_avail entered (q_enable %u, "
			  "desc 0x%llx avail 0x%llx used 0x%llx)", vb->q_enable,
			  (unsigned long long)vb->desc_addr,
			  (unsigned long long)vb->avail_addr,
			  (unsigned long long)vb->used_addr);
	if (vb->avail_addr == 0 || vb->desc_addr == 0 || vb->used_addr == 0)
		return;
	/* queue_enable is the spec's "this queue is set up" bit; DRIVER_OK only
	 * says the driver has finished configuring every queue. A driver is
	 * allowed to touch a queue between the two, and ours reads its own boot
	 * sector before it settles, so gate on queue_enable. */
	if (!vb->q_enable)
		return;

	avail_idx = rd16(vm, vb->avail_addr + 2);
	log_debug("virtio-blk: avail.idx %u, last_avail %u, q_enable %u, "
		  "avail@0x%llx used@0x%llx", avail_idx, vb->last_avail,
		  vb->q_enable, (unsigned long long)vb->avail_addr,
		  (unsigned long long)vb->used_addr);
	while (vb->last_avail != avail_idx) {
		uint16_t head = rd16(vm, vb->avail_addr + AVAIL_HDR +
				     (uint64_t)(vb->last_avail % VIRTQ_SIZE) * 2);

		handle_chain(vm, vb, head);
		push_used(vm, vb, head, 0);
		vb->last_avail++;
		if (++guard > VIRTQ_SIZE) {
			/* A guest that lies about avail.idx must not spin the VMM
			 * forever; drop the backlog and let it recover. */
			log_warn("virtio-blk: avail ring wrapped unexpectedly");
			break;
		}
	}
}

/* ------------------------------------------------------------- registers */

static uint32_t common_read(struct vm *vm, struct virtio_blk *vb,
			    uint64_t off, int width)
{
	uint32_t v = 0;

	(void)vm;

	switch (off) {
	case VIRTIO_PCI_COMMON_DFSELECT:
		v = vb->dfselect;
		break;
	case VIRTIO_PCI_COMMON_DF:
		if (vb->dfselect == 0)          /* feature bits 0..31 */
			v = (1u << 0) | (1u << 1)   /* SIZE_MAX, SEG_MAX     */
			    | (1u << 4) | (1u << 5) /* BLK_SIZE, FLUSH? no-op */
			    | (1u << 9);            /* modern device: VERSION_1 */
		break;
	case VIRTIO_PCI_COMMON_GFSELECT:
		v = vb->gfselect;
		break;
	case VIRTIO_PCI_COMMON_GF:
		/* No features accepted yet: the guest's chosen bits are not
		 * needed because we implement the whole minimal set ourselves. */
		v = 0;
		break;
	case VIRTIO_PCI_COMMON_NUMQ:
		v = 1;
		break;
	case VIRTIO_PCI_COMMON_STATUS:
		v = vb->status;
		break;
	case VIRTIO_PCI_COMMON_Q_SELECT:
		v = vb->q_select;
		break;
	case VIRTIO_PCI_COMMON_Q_SIZE:
		v = VIRTQ_SIZE;
		break;
	case VIRTIO_PCI_COMMON_Q_ENABLE:
		v = vb->q_enable;
		break;
	case VIRTIO_PCI_COMMON_Q_NOFF:
		v = 0;                  /* notification needs no offset */
		break;
	case VIRTIO_PCI_COMMON_VERSION:
		v = 1;                  /* virtio 1.0 shared-memory layout */
		break;
	case VIRTIO_PCI_COMMON_Q_DESC:
	case VIRTIO_PCI_COMMON_Q_AVAIL:
	case VIRTIO_PCI_COMMON_Q_USED:
	case VIRTIO_PCI_COMMON_Q_NOTIFY:
		/* 32-bit halves of the 64-bit guest-physical addresses. */
		if (width == 4) {
			uint64_t a = off == VIRTIO_PCI_COMMON_Q_DESC ?
					     vb->desc_addr :
				     off == VIRTIO_PCI_COMMON_Q_AVAIL ?
					     vb->avail_addr :
				     off == VIRTIO_PCI_COMMON_Q_USED ?
					     vb->used_addr : vb->notify_addr;
			v = (uint32_t)a;
		}
		break;
	default:
		/* A read of an unimplemented register returns 0 rather than
		 * trapping: real devices do the same, and a driver probing them
		 * must not see an error. */
		v = 0;
		break;
	}
	return v;
}

static void mmio_write(struct vm *vm, void *dev, uint64_t addr, int width,
		       uint32_t value)
{
	struct virtio_blk *vb = dev;
	uint64_t off = addr - VIRTIO_MMIO_PCI_BAR0_BASE;

	(void)width;

	/* The notify region is a doorbell page: the value written is the queue
	 * index, so a write anywhere in it means "go look at the rings". */
	if (off >= VIRTIO_CFG_NOTIFY_OFF &&
	    off < VIRTIO_CFG_NOTIFY_OFF + VIRTIO_CFG_NOTIFY_LEN) {
		process_avail(vm, vb);
		return;
	}
	if (off >= VIRTIO_CFG_DEVICE_OFF)
		return;                 /* device config is read-only here */

	switch (off) {
	case VIRTIO_PCI_COMMON_DFSELECT:
		vb->dfselect = (uint8_t)value;
		break;
	case VIRTIO_PCI_COMMON_GFSELECT:
		vb->gfselect = (uint8_t)value;
		break;
	case VIRTIO_PCI_COMMON_STATUS:
		vb->status = (uint8_t)value;
		log_debug("virtio-blk: status -> 0x%02x", vb->status);
		break;
	case VIRTIO_PCI_COMMON_Q_SELECT:
		vb->q_select = (uint16_t)value;
		break;
	case VIRTIO_PCI_COMMON_Q_ENABLE:
		vb->q_enable = (uint16_t)value;
		if (vb->q_enable) {
			vb->last_avail = rd16(vm, vb->avail_addr + 2);
			/* Q_NOTIFY is read-only, so notify_addr stays 0; the three
			 * ring addresses are what the guest published. */
			log_info("virtio-blk: queue 0 enabled (size %d, desc "
				 "0x%08llx, avail 0x%08llx, used 0x%08llx)",
				 VIRTQ_SIZE,
				 (unsigned long long)vb->desc_addr,
				 (unsigned long long)vb->avail_addr,
				 (unsigned long long)vb->used_addr);
		}
		break;
	case VIRTIO_PCI_COMMON_Q_DESC:
	case VIRTIO_PCI_COMMON_Q_DESC + 4:
	case VIRTIO_PCI_COMMON_Q_AVAIL:
	case VIRTIO_PCI_COMMON_Q_AVAIL + 4:
	case VIRTIO_PCI_COMMON_Q_USED:
	case VIRTIO_PCI_COMMON_Q_USED + 4:
	case VIRTIO_PCI_COMMON_Q_NOTIFY:
	case VIRTIO_PCI_COMMON_Q_NOTIFY + 4: {
		uint64_t *slot = off < VIRTIO_PCI_COMMON_Q_AVAIL ?
				     &vb->desc_addr :
				 off < VIRTIO_PCI_COMMON_Q_USED ?
				     &vb->avail_addr :
				 off < VIRTIO_PCI_COMMON_Q_NOTIFY ?
				     &vb->used_addr : &vb->notify_addr;
		int hi = (int)(off & 4);

		if (hi)
			*slot = (*slot & 0xFFFFFFFFull) | ((uint64_t)value << 32);
		else
			*slot = (*slot & 0xFFFFFFFF00000000ull) | value;
		break;
	}
	default:
		break;
	}
}

static uint32_t device_cfg_read(const struct virtio_blk *vb, uint64_t off)
{
	switch (off) {
	case 0x00:                      /* capacity, low half  */
		return vb->capacity;
	case 0x04:                      /* capacity, high half */
		return 0;               /* our images are < 2 TiB */
	case 0x14:                      /* blk_size: fixed 512 */
		return 512;
	default:
		return 0;
	}
}

static uint32_t mmio_read(struct vm *vm, void *dev, uint64_t addr, int width)
{
	struct virtio_blk *vb = dev;
	uint64_t off = addr - VIRTIO_MMIO_PCI_BAR0_BASE;

	(void)width;

	/* Reading the used ring is how a polling driver asks "are we done?": if
	 * a chain is still sitting in the avail ring, finish it first, so the
	 * read the guest is about to do sees the new used.idx. */
	if (off >= VIRTIO_CFG_NOTIFY_OFF)
		process_avail(vm, vb);

	if (off >= VIRTIO_CFG_DEVICE_OFF)
		return device_cfg_read(vb, off - VIRTIO_CFG_DEVICE_OFF);
	if (off >= VIRTIO_CFG_NOTIFY_OFF)
		return 0;               /* the doorbell has no readable state */
	return common_read(vm, vb, off, width);
}

/* --------------------------------------------------------------- device */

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
	vb->disk = disk;
	vb->disk_bytes = disk_size;
	/* Round up: a boot image is rarely a whole number of sectors, and a
	 * guest must still be able to read the last, partial one. */
	vb->disk_size = (disk_size + 511) & ~(uint64_t)511;
	vb->capacity = (uint32_t)(vb->disk_size / 512);
	log_info("virtio-blk: %u sectors, capacity in config space (PCI "
		 "1af4:1042)", vb->capacity);
}

/*
 * Three vendor-specific capabilities, one per region of the BAR:
 *   struct virtio_pci_cap { u8 cap_vndr; u8 cap_next; u8 cap_len;
 *                           u8 cfg_type; u8 bar; u8[3] pad;
 *                           u32 offset; u32 length; u32 notify_off_multiplier; }
 * The bodies below are the bytes after (cap_vndr, cap_next), so cfg_type first.
 */
static const uint8_t common_cfg_body[] = {
	VIRTIO_PCI_CAP_COMMON, 0x00, 0x00, 0x00, 0x00,
	VIRTIO_CFG_COMMON_OFF & 0xFF, (VIRTIO_CFG_COMMON_OFF >> 8) & 0xFF,
	(VIRTIO_CFG_COMMON_OFF >> 16) & 0xFF, (VIRTIO_CFG_COMMON_OFF >> 24) & 0xFF,
	VIRTIO_CFG_COMMON_LEN & 0xFF, (VIRTIO_CFG_COMMON_LEN >> 8) & 0xFF,
	(VIRTIO_CFG_COMMON_LEN >> 16) & 0xFF, (VIRTIO_CFG_COMMON_LEN >> 24) & 0xFF,
	0x00, 0x00, 0x00, 0x00, /* notify_off_multiplier: unused here */
};

static const uint8_t notify_cfg_body[] = {
	VIRTIO_PCI_CAP_NOTIFY, 0x00, 0x00, 0x00, 0x00,
	VIRTIO_CFG_NOTIFY_OFF & 0xFF, (VIRTIO_CFG_NOTIFY_OFF >> 8) & 0xFF,
	(VIRTIO_CFG_NOTIFY_OFF >> 16) & 0xFF, (VIRTIO_CFG_NOTIFY_OFF >> 24) & 0xFF,
	VIRTIO_CFG_NOTIFY_LEN & 0xFF, (VIRTIO_CFG_NOTIFY_LEN >> 8) & 0xFF,
	(VIRTIO_CFG_NOTIFY_LEN >> 16) & 0xFF, (VIRTIO_CFG_NOTIFY_LEN >> 24) & 0xFF,
	0x04, 0x00, 0x00, 0x00, /* notify_off_multiplier = 4: one u16 per
				 * queue, padded to a 32-bit slot        */
};

static const uint8_t device_cfg_body[] = {
	VIRTIO_PCI_CAP_DEVICE, 0x00, 0x00, 0x00, 0x00,
	VIRTIO_CFG_DEVICE_OFF & 0xFF, (VIRTIO_CFG_DEVICE_OFF >> 8) & 0xFF,
	(VIRTIO_CFG_DEVICE_OFF >> 16) & 0xFF, (VIRTIO_CFG_DEVICE_OFF >> 24) & 0xFF,
	VIRTIO_CFG_DEVICE_LEN & 0xFF, (VIRTIO_CFG_DEVICE_LEN >> 8) & 0xFF,
	(VIRTIO_CFG_DEVICE_LEN >> 16) & 0xFF, (VIRTIO_CFG_DEVICE_LEN >> 24) & 0xFF,
	0x00, 0x00, 0x00, 0x00,
};

static const struct pci_capability blk_caps[] = {
	{ .id = VIRTIO_PCI_CAP_VNDR, .offset = 0x50, .len = 18,
	  .body = common_cfg_body },
	{ .id = VIRTIO_PCI_CAP_VNDR, .offset = 0x62, .len = 18,
	  .body = notify_cfg_body },
	{ .id = VIRTIO_PCI_CAP_VNDR, .offset = 0x74, .len = 18,
	  .body = device_cfg_body },
};

void virtio_blk_pci_device(struct virtio_blk *vb, struct pci_device *pci)
{
	if (vb == NULL || pci == NULL)
		return;
	memset(pci, 0, sizeof(*pci));
	pci->vendor_id = VIRTIO_PCI_VENDOR;
	pci->device_id = VIRTIO_PCI_DEV_BLK;
	pci->revision = 1;
	pci->class_code = 0x01;   /* mass storage */
	pci->subclass = 0x00;     /* SCSI-ish block device */
	pci->prog_if = 0x00;
	pci->bars[0].size = VIRTIO_MMIO_SIZE;
	pci->bars[0].is_mmio = 1;
	pci->caps = blk_caps;
	pci->ncaps = (int)(sizeof(blk_caps) / sizeof(blk_caps[0]));
	pci->priv = vb;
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
	.mmio_read = mmio_read,
	.mmio_write = mmio_write,
};
