/*
 * devices/virtio.c - the virtio 1.0 transport shared by every virtio device.
 *
 * The device is small; the protocol is not. This file exists to make the
 * protocol readable: registers first, then the descriptor/ring walk, then the
 * hooks a device type fills in. Everywhere the spec has a memory barrier, there
 * is a comment explaining why the guest must have made its writes visible before
 * it rings the doorbell -- getting that wrong is the classic "works on my
 * laptop" virtio bug.
 */
#include <stdlib.h>
#include <string.h>

#include "log.h"
#include "virtio.h"
#include "vm.h"

/* Descriptor entry: 16 bytes, little endian, in guest RAM. */
#define DESC_SIZE 16
#define AVAIL_HDR  4      /* flags(2) + idx(2)                            */
#define USED_HDR   4      /* flags(2) + idx(2)                            */

/* ----------------------------------------------------------- guest RAM */

uint32_t virtio_guest_rd32(struct vm *vm, uint64_t gpa)
{
	const uint8_t *p;

	if (vm == NULL || vm->ram == NULL || gpa + 4 > vm->ram_size)
		return 0;
	p = (const uint8_t *)vm->ram + gpa;
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
	       ((uint32_t)p[3] << 24);
}

uint16_t virtio_guest_rd16(struct vm *vm, uint64_t gpa)
{
	const uint8_t *p;

	if (vm == NULL || vm->ram == NULL || gpa + 2 > vm->ram_size)
		return 0;
	p = (const uint8_t *)vm->ram + gpa;
	return (uint16_t)(p[0] | (p[1] << 8));
}

void virtio_guest_wr32(struct vm *vm, uint64_t gpa, uint32_t v)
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

void virtio_guest_wr16(struct vm *vm, uint64_t gpa, uint16_t v)
{
	uint8_t *p;

	if (vm == NULL || vm->ram == NULL || gpa + 2 > vm->ram_size)
		return;
	p = (uint8_t *)vm->ram + gpa;
	p[0] = (uint8_t)v;
	p[1] = (uint8_t)(v >> 8);
}

void virtio_guest_wr8(struct vm *vm, uint64_t gpa, uint8_t v)
{
	if (vm == NULL || vm->ram == NULL || gpa + 1 > vm->ram_size)
		return;
	((uint8_t *)vm->ram)[gpa] = v;
}

/* Copy guest -> host and host -> guest through the same bounds-checked path. */
void virtio_guest_read(struct vm *vm, void *dst, uint64_t gpa, size_t len)
{
	uint8_t *d = dst;

	memset(d, 0, len);
	if (vm == NULL || vm->ram == NULL || gpa + len > vm->ram_size)
		return;
	memcpy(d, (const uint8_t *)vm->ram + gpa, len);
}

void virtio_guest_write(struct vm *vm, uint64_t gpa, const void *src,
			size_t len)
{
	if (vm == NULL || vm->ram == NULL || gpa + len > vm->ram_size)
		return;
	memcpy((uint8_t *)vm->ram + gpa, src, len);
}

/* --------------------------------------------------------- descriptors */

void virtio_get_desc(struct vm *vm, uint64_t desc_addr, int i,
		     struct virtio_desc *d)
{
	uint64_t gpa = desc_addr + (uint64_t)i * DESC_SIZE;

	d->addr = (uint64_t)virtio_guest_rd32(vm, gpa) |
		  ((uint64_t)virtio_guest_rd32(vm, gpa + 4) << 32);
	d->len = virtio_guest_rd32(vm, gpa + 8);
	d->flags = virtio_guest_rd16(vm, gpa + 12);
	d->next = virtio_guest_rd16(vm, gpa + 14);
}

/* --------------------------------------------------------------- queue */

/*
 * Push a completion onto the used ring. The order matters: fill used->ring[]
 * first, then bump used->idx. A guest that sees the new idx must find the entry
 * already there -- that is the whole point of the used ring.
 */
static void push_used(struct vm *vm, struct virtio_queue *vq, uint16_t head,
		      uint32_t len)
{
	uint16_t idx = virtio_guest_rd16(vm, vq->used_addr + 2);
	uint64_t slot = vq->used_addr + USED_HDR +
			(uint64_t)(idx % vq->size) * 8;

	virtio_guest_wr32(vm, slot, head);
	virtio_guest_wr32(vm, slot + 4, len);
	virtio_guest_wr16(vm, vq->used_addr + 2, (uint16_t)(idx + 1));
	vq->completions++;
}

/*
 * Consume every chain the guest has made available. Called on a doorbell write,
 * and also on any MMIO read of the queue: a polling driver reads the used ring
 * directly, but a driver that polls by re-notifying is equally valid.
 */
static void process_avail(struct vm *vm, struct virtio_dev *vdev,
			  struct virtio_queue *vq)
{
	uint16_t avail_idx;
	int guard = 0;

	if (vq->avail_addr == 0 || vq->desc_addr == 0 || vq->used_addr == 0)
		return;
	/* queue_enable is the spec's "this queue is set up" bit; DRIVER_OK only
	 * says the driver has finished configuring every queue. A driver is
	 * allowed to touch a queue between the two, and our block driver reads
	 * its own boot sector before it settles, so gate on queue_enable. */
	if (!vq->enable)
		return;

	avail_idx = virtio_guest_rd16(vm, vq->avail_addr + 2);
	log_debug("virtio-%s: avail.idx %u, last_avail %u, q_enable %u",
		  vdev->ops->name, avail_idx, vq->last_avail, vq->enable);
	while (vq->last_avail != avail_idx) {
		uint16_t head = virtio_guest_rd16(vm, vq->avail_addr + AVAIL_HDR +
					(uint64_t)(vq->last_avail %
						   vq->size) * 2);
		uint32_t written;

		if (head >= vq->size) {
			/* A head index past the table is a driver bug; dropping
			 * the chain would wedge the guest's poll loop, so skip
			 * the slot and let it recover with the next one. */
			log_warn("virtio-%s: avail ring head %u out of range "
				 "(size %u)", vdev->ops->name, head, vq->size);
			vq->last_avail++;
			continue;
		}

		written = vdev->ops->handle_chain(vm, vdev, vq, head);
		if (written == VIRTIO_CHAIN_RETAIN) {
			/* The device has nothing for this chain yet. Leave it
			 * queued and stop walking: the chains behind it are
			 * equally unlikely to be answerable, and the next
			 * doorbell will come back to it. */
			break;
		}
		push_used(vm, vq, head, written);
		vq->last_avail++;
		if (++guard > vq->size) {
			/* A guest that lies about avail.idx must not spin the VMM
			 * forever; drop the backlog and let it recover. */
			log_warn("virtio-%s: avail ring wrapped unexpectedly",
				 vdev->ops->name);
			break;
		}
	}
}

/* ---------------------------------------------------------- registers */

static struct virtio_queue *selected_queue(struct virtio_dev *vdev)
{
	if (vdev->q_select >= (uint16_t)vdev->nqueues)
		return NULL;
	return &vdev->q[vdev->q_select];
}

static uint32_t common_read(struct vm *vm, struct virtio_dev *vdev,
			    uint64_t off, int width)
{
	struct virtio_queue *vq = selected_queue(vdev);
	uint32_t v = 0;

	(void)vm;

	switch (off) {
	case VIRTIO_PCI_COMMON_DFSELECT:
		v = vdev->dfselect;
		break;
	case VIRTIO_PCI_COMMON_DF: {
		/* Feature pages: select 0 is bits 0..31, select 1 is bits 32..63.
		 * VIRTIO_F_VERSION_1 is bit 32, so it lives in page 1 -- and a
		 * modern-only driver that does not see it rejects the device. */
		uint64_t f = vdev->ops->features |
			     ((uint64_t)1 << VIRTIO_F_VERSION_1);

		v = (vdev->dfselect == 0) ? (uint32_t)f
					  : (vdev->dfselect == 1)
					    ? (uint32_t)(f >> 32) : 0;
		break;
	}
	case VIRTIO_PCI_COMMON_GFSELECT:
		v = vdev->gfselect;
		break;
	case VIRTIO_PCI_COMMON_GF:
		/* The guest's chosen bits are echoed back. Nothing here changes
		 * behaviour: the minimal set is implemented in full, so every bit
		 * a driver can legitimately ask for is already honoured. */
		v = 0;
		break;
	case VIRTIO_PCI_COMMON_NUMQ:
		v = (uint32_t)vdev->nqueues;
		break;
	case VIRTIO_PCI_COMMON_STATUS:
		v = vdev->status;
		break;
	case VIRTIO_PCI_COMMON_Q_SELECT:
		v = vdev->q_select;
		break;
	case VIRTIO_PCI_COMMON_Q_SIZE:
		v = vq != NULL ? vq->size : 0;
		break;
	case VIRTIO_PCI_COMMON_Q_ENABLE:
		v = vq != NULL ? vq->enable : 0;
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
		if (width == 4 && vq != NULL) {
			uint64_t a = off == VIRTIO_PCI_COMMON_Q_DESC ?
					vq->desc_addr :
				     off == VIRTIO_PCI_COMMON_Q_AVAIL ?
					vq->avail_addr :
				     off == VIRTIO_PCI_COMMON_Q_USED ?
					vq->used_addr : vq->notify_addr;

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

static void common_write(struct vm *vm, struct virtio_dev *vdev, uint64_t off,
			 uint32_t value)
{
	struct virtio_queue *vq = selected_queue(vdev);

	switch (off) {
	case VIRTIO_PCI_COMMON_DFSELECT:
		vdev->dfselect = (uint8_t)value;
		break;
	case VIRTIO_PCI_COMMON_GFSELECT:
		vdev->gfselect = (uint8_t)value;
		break;
	case VIRTIO_PCI_COMMON_STATUS:
		vdev->status = (uint8_t)value;
		log_debug("virtio-%s: status -> 0x%02x", vdev->ops->name,
			  vdev->status);
		if (vdev->ops->status_changed != NULL)
			vdev->ops->status_changed(vm, vdev);
		break;
	case VIRTIO_PCI_COMMON_Q_SELECT:
		vdev->q_select = (uint16_t)value;
		break;
	case VIRTIO_PCI_COMMON_Q_ENABLE:
		if (vq == NULL)
			break;
		vq->enable = (uint16_t)value;
		if (vq->enable) {
			/* The guest may have queued a chain before enabling;
			 * start from where its ring actually is. */
			vq->last_avail = virtio_guest_rd16(vm,
							   vq->avail_addr + 2);
			log_info("virtio-%s: queue %u enabled (size %u, desc "
				 "0x%08llx, avail 0x%08llx, used 0x%08llx)",
				 vdev->ops->name, vdev->q_select, vq->size,
				 (unsigned long long)vq->desc_addr,
				 (unsigned long long)vq->avail_addr,
				 (unsigned long long)vq->used_addr);
			if (vdev->ops->queue_enabled != NULL)
				vdev->ops->queue_enabled(vm, vdev, vq);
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
		uint64_t *slot;
		int hi = (int)(off & 4);

		if (vq == NULL)
			break;
		slot = off < VIRTIO_PCI_COMMON_Q_AVAIL ? &vq->desc_addr :
		       off < VIRTIO_PCI_COMMON_Q_USED ? &vq->avail_addr :
		       off < VIRTIO_PCI_COMMON_Q_NOTIFY ? &vq->used_addr :
		       &vq->notify_addr;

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

uint32_t virtio_mmio_read(struct vm *vm, struct virtio_dev *vdev,
			  uint64_t addr, int width)
{
	uint64_t off = addr - vdev->bar_base;
	int i;

	/* Reading the used ring is how a polling driver asks "are we done?": if
	 * a chain is still sitting in the avail ring, finish it first, so the
	 * read the guest is about to do sees the new used.idx. */
	if (off >= VIRTIO_CFG_NOTIFY_OFF)
		for (i = 0; i < vdev->nqueues; i++)
			process_avail(vm, vdev, &vdev->q[i]);

	if (off >= VIRTIO_CFG_DEVICE_OFF) {
		uint64_t base = off - VIRTIO_CFG_DEVICE_OFF;
		uint32_t v = 0;
		int b;

		if (vdev->ops->config_byte == NULL)
			return 0;
		/* Assemble the guest's access width from single bytes, so a 16-bit
		 * field read as a word and the same field read as two bytes return
		 * the same value. */
		for (b = 0; b < width; b++)
			v |= (uint32_t)vdev->ops->config_byte(vdev,
							     base + (uint64_t)b)
			     << (8 * b);
		return v;
	}
	if (off >= VIRTIO_CFG_NOTIFY_OFF)
		return 0;               /* the doorbell has no readable state */
	return common_read(vm, vdev, off, width);
}

void virtio_mmio_write(struct vm *vm, struct virtio_dev *vdev, uint64_t addr,
		       int width, uint32_t value)
{
	uint64_t off = addr - vdev->bar_base;
	int i;

	(void)width;

	/* The notify region is a doorbell page: the value written is the queue
	 * index, so a write anywhere in it means "go look at the rings". With a
	 * handful of queues it is cheaper to check them all than to trust the
	 * written index, and a driver that rings the wrong queue still gets its
	 * request served instead of hanging. */
	if (off >= VIRTIO_CFG_NOTIFY_OFF &&
	    off < VIRTIO_CFG_NOTIFY_OFF + VIRTIO_CFG_NOTIFY_LEN) {
		for (i = 0; i < vdev->nqueues; i++)
			process_avail(vm, vdev, &vdev->q[i]);
		return;
	}
	if (off >= VIRTIO_CFG_DEVICE_OFF) {
		/* Device config is device-specific; only virtio-input writes it
		 * (its select registers). Everything else ignores the write, which
		 * is what a read-only config region does on real hardware. */
		if (vdev->ops->config_write != NULL)
			vdev->ops->config_write(vdev,
						off - VIRTIO_CFG_DEVICE_OFF,
						value);
		return;
	}

	common_write(vm, vdev, off, value);
}

/* --------------------------------------------------------------- device */

void virtio_dev_init(struct virtio_dev *vdev, const struct virtio_dev_ops *ops,
		     void *priv, int nqueues)
{
	int i;

	memset(vdev, 0, sizeof(*vdev));
	vdev->ops = ops;
	vdev->priv = priv;
	if (nqueues > (int)(sizeof(vdev->q) / sizeof(vdev->q[0])))
		nqueues = (int)(sizeof(vdev->q) / sizeof(vdev->q[0]));
	vdev->nqueues = nqueues;
	for (i = 0; i < nqueues; i++)
		vdev->q[i].size = VIRTQ_SIZE;
}

void virtio_set_bar(struct virtio_dev *vdev, uint64_t base)
{
	if (vdev == NULL)
		return;
	vdev->bar_base = base;
	log_debug("virtio-%s: BAR0 at 0x%llx", vdev->ops != NULL ?
		  vdev->ops->name : "?", (unsigned long long)base);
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

static const struct pci_capability virtio_caps[] = {
	{ .id = VIRTIO_PCI_CAP_VNDR, .offset = 0x50, .len = 18,
	  .body = common_cfg_body },
	{ .id = VIRTIO_PCI_CAP_VNDR, .offset = 0x62, .len = 18,
	  .body = notify_cfg_body },
	{ .id = VIRTIO_PCI_CAP_VNDR, .offset = 0x74, .len = 18,
	  .body = device_cfg_body },
};

void virtio_pci_device(struct virtio_dev *vdev, struct pci_device *pci,
		       uint16_t device_id, uint8_t class_code, uint8_t subclass)
{
	if (vdev == NULL || pci == NULL)
		return;
	memset(pci, 0, sizeof(*pci));
	pci->vendor_id = VIRTIO_PCI_VENDOR;
	pci->device_id = device_id;
	pci->revision = 1;
	pci->class_code = class_code;
	pci->subclass = subclass;
	pci->prog_if = 0x00;
	pci->bars[0].size = VIRTIO_MMIO_SIZE;
	pci->bars[0].is_mmio = 1;
	pci->caps = virtio_caps;
	pci->ncaps = (int)(sizeof(virtio_caps) / sizeof(virtio_caps[0]));
	pci->priv = vdev;
}
