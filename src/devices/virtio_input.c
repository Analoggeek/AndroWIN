/*
 * devices/virtio_input.c - virtio 1.0 keyboard: the event half.
 *
 * The transport (registers, rings, descriptor table, PCI capabilities) is in
 * virtio.c and shared with virtio-blk. What is left here is what makes an input
 * device an input device: a device ID block and a string table the guest can read,
 * and an event queue it fills with 8-byte key events.
 *
 * The event queue is the interesting one. A block request names a buffer and the
 * device writes into it; an input event has no request at all -- the driver just
 * keeps handing the device writable buffers, and the device consumes them as keys
 * arrive. A device with nothing to say simply leaves them alone. That asymmetry is
 * why input devices are the ones that get queue-full handling wrong, so the "no
 * buffer, keep the rest of the keypress for later" path below is explicit and
 * counted rather than quietly dropping events.
 */
#include <stdlib.h>
#include <string.h>

#include "log.h"
#include "pci.h"
#include "virtio_input.h"
#include "vm.h"

/* ------------------------------------------------------------ the maps */

struct keymap {
	char     ch;
	uint16_t code;
};

/*
 * A deliberately tiny map: the milestone proves an event travels guest-ward, and
 * these are the keys its payload presses. A full keymap belongs in the payload or
 * in a later milestone that has a real console, not in the device.
 */
static const struct keymap keymaps[] = {
	{ 'a', VIRTIO_KEY_A },
	{ 'd', VIRTIO_KEY_D },
	{ 'm', VIRTIO_KEY_M },
	{ 'x', VIRTIO_KEY_X },
	{ '\n', VIRTIO_KEY_ENTER },
	{ '\r', VIRTIO_KEY_ENTER },
};

static int lookup_key(char c, uint16_t *code)
{
	size_t i;

	for (i = 0; i < sizeof(keymaps) / sizeof(keymaps[0]); i++)
		if (keymaps[i].ch == c) {
			*code = keymaps[i].code;
			return 0;
		}
	return -1;
}

/* ------------------------------------------------------- device config */

static const char input_name[] = "vmmon-virtio-keyboard";
static const char input_serial[] = "vmmon-kbd-0";

/* String selectors: the ID block occupies bytes 0x00..0x0F, so the first string
 * starts right after it. A selector is a byte offset into that block, and a guest
 * that read one as a pointer would be reading garbage -- the whole reason the
 * strings live in a region the guest can stream out instead of four bytes of
 * addresses. */
#define SEL_NAME   0x10
#define SEL_SERIAL (SEL_NAME + sizeof(input_name))
#define SEL_DEVID  (SEL_SERIAL + sizeof(input_serial))

/*
 * struct virtio_input_config, per the spec:
 *   0x00 u8 select      0x01 u8 subsel      0x02 u8 size
 *   0x03 u8 reserved[5] 0x08 u8 data[]
 *
 * SIZE is how many bytes the selected region has and the data window at 0x08 is
 * where the guest reads them. Getting SIZE or that offset wrong is the classic
 * input bug: a driver sizes its buffer from SIZE, then reads from DATA, and a
 * device that put its payload at 0x02 hands back the select registers.
 */
#define VIRTIO_INPUT_CFG_SIZE   0x02
#define VIRTIO_INPUT_CFG_DATA   0x08

static void build_id_block(uint8_t *id)
{
	memset(id, 0, 0x10);
	id[0x00] = VIRTIO_INPUT_ID_BUSTYPE & 0xFF;
	id[0x01] = VIRTIO_INPUT_ID_BUSTYPE >> 8;
	id[0x02] = VIRTIO_INPUT_ID_VENDOR & 0xFF;
	id[0x03] = VIRTIO_INPUT_ID_VENDOR >> 8;
	id[0x04] = VIRTIO_INPUT_ID_PRODUCT & 0xFF;
	id[0x05] = VIRTIO_INPUT_ID_PRODUCT >> 8;
	id[0x06] = VIRTIO_INPUT_ID_VERSION & 0xFF;
	id[0x07] = VIRTIO_INPUT_ID_VERSION >> 8;
	id[0x08] = SEL_NAME & 0xFF;
	id[0x09] = SEL_NAME >> 8;
	id[0x0A] = SEL_SERIAL & 0xFF;
	id[0x0B] = SEL_SERIAL >> 8;
	id[0x0C] = SEL_DEVID & 0xFF;
	id[0x0D] = SEL_DEVID >> 8;
	/* ID_SIZE: bytes from 0x0E to the end of the ID block, i.e. where the
	 * selectors stop being part of it. */
	id[0x0E] = 0x0E;
	id[0x0F] = 0x00;
}

static uint8_t selected_size(struct virtio_input *vi)
{
	switch (vi->cfg_select) {
	case VIRTIO_INPUT_CFG_ID:
		return 0x10;            /* the ID block is 16 bytes */
	case VIRTIO_INPUT_CFG_EV_BITS:
		/* One byte of bitmap covers every code we emit. */
		return 1;
	case VIRTIO_INPUT_CFG_STRING:
		return (uint8_t)vi->str_len;
	default:
		return 0;
	}
}

static uint8_t selected_byte(struct virtio_input *vi, uint64_t i)
{
	switch (vi->cfg_select) {
	case VIRTIO_INPUT_CFG_ID: {
		uint8_t id[0x10];

		build_id_block(id);
		return i < sizeof(id) ? id[i] : 0;
	}
	case VIRTIO_INPUT_CFG_EV_BITS:
		/* A bitmap of the codes this device can emit. subsel 0 is EV_SYN,
		 * subsel 1 is EV_KEY; both have a bit set, which is how a driver
		 * decides the device supports that event type at all. */
		if (i == 0 && (vi->cfg_subsel == 0 || vi->cfg_subsel == 1))
			return 1;
		return 0;
	case VIRTIO_INPUT_CFG_STRING:
		if (vi->str != NULL && i < vi->str_len)
			return vi->str[i];
		return 0;
	default:
		return 0;
	}
}

static uint8_t cfg_byte(struct virtio_dev *vdev, uint64_t off)
{
	struct virtio_input *vi = vdev->priv;

	switch (off) {
	case 0x00:
		return vi->cfg_select;
	case 0x01:
		return vi->cfg_subsel;
	case VIRTIO_INPUT_CFG_SIZE:
		return selected_size(vi);
	default:
		if (off >= VIRTIO_INPUT_CFG_DATA)
			return selected_byte(vi, off - VIRTIO_INPUT_CFG_DATA);
		return 0;               /* reserved */
	}
}

/*
 * Selecting a string resolves its selector once, here, rather than on every byte
 * the guest streams: a byte read is then a bounds check and an index.
 */
static void cfg_write(struct virtio_dev *vdev, uint64_t off, uint32_t value)
{
	struct virtio_input *vi = vdev->priv;

	if (off == 0x00) {
		vi->cfg_select = (uint8_t)value;
		vi->str = NULL;
		vi->str_len = 0;
		if (vi->cfg_select == VIRTIO_INPUT_CFG_STRING) {
			if (vi->cfg_subsel == SEL_NAME) {
				vi->str = (const uint8_t *)input_name;
				vi->str_len = sizeof(input_name);
			} else if (vi->cfg_subsel == SEL_SERIAL) {
				vi->str = (const uint8_t *)input_serial;
				vi->str_len = sizeof(input_serial);
			}
		}
		return;
	}
	if (off == 0x01)
		vi->cfg_subsel = (uint8_t)value;
}

/* --------------------------------------------------------- event queue */

/*
 * Queue 1 is the status queue: the guest sends LED state, we consume it and never
 * answer. It shares the chain-walk code with the event queue, which is why it has a
 * handler at all instead of being ignored.
 */
static uint32_t status_handle(struct vm *vm, struct virtio_dev *vdev,
			      struct virtio_queue *vq, uint16_t head)
{
	struct virtio_input *vi = vdev->priv;
	struct virtio_desc d;

	virtio_get_desc(vm, vq->desc_addr, head, &d);
	if (!(d.flags & VIRTQ_DESC_F_WRITE) && d.len >= 8) {
		struct virtio_input_event ev;

		virtio_guest_read(vm, &ev, d.addr, sizeof(ev));
		if (ev.type == VIRTIO_EV_KEY)
			vi->led_state = (uint8_t)ev.value;
	}
	log_debug("virtio-input: status queue event consumed");
	return 0;
}

static uint32_t event_handle(struct vm *vm, struct virtio_dev *vdev,
			     struct virtio_queue *vq, uint16_t head);

/* Event queue (0) and status queue (1) differ in direction, not in transport. */
static uint32_t input_chain(struct vm *vm, struct virtio_dev *vdev,
			    struct virtio_queue *vq, uint16_t head)
{
	if (vq == &vdev->q[1])
		return status_handle(vm, vdev, vq, head);
	return event_handle(vm, vdev, vq, head);
}

/*
 * Fill one guest buffer with one event from the pending key sequence and return
 * the number of bytes written. Returns VIRTIO_CHAIN_RETAIN when there is nothing
 * to report or no usable buffer: the chain then stays queued, untouched, which is
 * what lets a guest queue buffers before any key exists and still poll them
 * later. Completing them empty would be indistinguishable, to the driver, from
 * four events that all say zero.
 *
 * A keypress is four events -- press, SYN, release, SYN -- and one event is one
 * buffer, so `pending_stage` carries the sequence across doorbells instead of
 * dropping the release when the driver is short of buffers. `pending` is a FIFO:
 * keys are typed in order, so the oldest key goes first.
 */
static uint32_t event_handle(struct vm *vm, struct virtio_dev *vdev,
			     struct virtio_queue *vq, uint16_t head)
{
	struct virtio_input *vi = vdev->priv;
	struct virtio_desc d;
	struct virtio_input_event ev;
	uint16_t code;

	(void)head;

	if (vi->npending == 0)
		return VIRTIO_CHAIN_RETAIN;
	if (lookup_key((char)vi->pending[0], &code) < 0) {
		/* Only reachable if the map changed under a queued key: drop the
		 * key rather than emit a stale code forever. */
		memmove(vi->pending, vi->pending + 1,
			(size_t)(vi->npending - 1));
		vi->npending--;
		vi->pending_stage = 0;
		return VIRTIO_CHAIN_RETAIN;
	}

	virtio_get_desc(vm, vq->desc_addr, head, &d);
	/* An input buffer must be writable and hold a whole event. A buffer that
	 * is too small stays queued too: half an event is worse than none, and
	 * consuming the chain anyway would lose the event with nothing to show. */
	if (!(d.flags & VIRTQ_DESC_F_WRITE) || d.len < sizeof(ev)) {
		log_warn("virtio-input: event buffer too small (len %u, flags "
			 "0x%x)", d.len, d.flags);
		return VIRTIO_CHAIN_RETAIN;
	}

	memset(&ev, 0, sizeof(ev));
	switch (vi->pending_stage) {
	case 0:                         /* key down */
		ev.type = VIRTIO_EV_KEY;
		ev.code = code;
		ev.value = 1;
		break;
	case 2:                         /* key up */
		ev.type = VIRTIO_EV_KEY;
		ev.code = code;
		ev.value = 0;
		break;
	default:                        /* SYN_REPORT after each */
		ev.type = VIRTIO_EV_SYN;
		ev.code = 0;
		ev.value = 0;
		break;
	}
	virtio_guest_write(vm, d.addr, &ev, sizeof(ev));
	vi->events_sent++;
	/* vq->last_avail is advanced by the transport after this returns: it owns
	 * the ring walk. Advancing it here too skipped every other buffer. */
	if (++vi->pending_stage == 4) {
		vi->pending_stage = 0;
		log_info("virtio-input: key '%c' delivered (code %u)",
			 vi->pending[0], code);
		memmove(vi->pending, vi->pending + 1,
			(size_t)(vi->npending - 1));
		vi->npending--;
		vi->keys_sent++;
	}
	return sizeof(ev);
}

/* --------------------------------------------------------------- device */

static void set_bar(void *dev, uint64_t base)
{
	struct virtio_input *vi = dev;

	virtio_set_bar(&vi->vdev, base);
}

static int input_init(struct vm *vm, void *dev)
{
	(void)vm;
	(void)dev;
	return 0;
}

static uint32_t mmio_read(struct vm *vm, void *dev, uint64_t addr, int width)
{
	struct virtio_input *vi = dev;

	return virtio_mmio_read(vm, &vi->vdev, addr, width);
}

static void mmio_write(struct vm *vm, void *dev, uint64_t addr, int width,
		       uint32_t value)
{
	struct virtio_input *vi = dev;

	virtio_mmio_write(vm, &vi->vdev, addr, width, value);
}

int virtio_input_feed(struct virtio_input *vi, char c)
{
	uint16_t code;

	if (vi == NULL || lookup_key(c, &code) < 0)
		return -1;
	if (vi->npending >= (int)sizeof(vi->pending))
		return -1;
	/* Append: keys are typed in order, and pump() consumes from the front. */
	vi->pending[vi->npending++] = (uint8_t)c;
	return 0;
}

static const struct virtio_dev_ops input_dev_ops = {
	.name = "input",
	.features = 0,                  /* no optional features needed */
	.handle_chain = input_chain,
	.config_byte = cfg_byte,
	.config_write = cfg_write,
};

void virtio_input_init(struct virtio_input *vi)
{
	if (vi == NULL)
		return;
	memset(vi, 0, sizeof(*vi));
	virtio_dev_init(&vi->vdev, &input_dev_ops, vi, 2);
	log_info("virtio-input: keyboard, 2 queues (PCI 1af4:%04x)",
		 VIRTIO_PCI_DEV_INPUT);
}

void virtio_input_pci_device(struct virtio_input *vi, struct pci_device *pci)
{
	if (vi == NULL || pci == NULL)
		return;
	virtio_pci_device(&vi->vdev, pci, VIRTIO_PCI_DEV_INPUT,
			  0x09,   /* input device class */
			  0x00);  /* keyboard          */
}

const struct device_ops virtio_input_ops = {
	.name = "virtio-input",
	.mmio_base = 0,
	.mmio_size = VIRTIO_MMIO_SIZE,
	.init = input_init,
	.set_bar = set_bar,
	.mmio_read = mmio_read,
	.mmio_write = mmio_write,
};
