#ifndef VMMON_VIRTIO_INPUT_H
#define VMMON_VIRTIO_INPUT_H

#include <stdint.h>

#include "devices.h"
#include "virtio.h"

/*
 * virtio_input.h - a virtio 1.0 keyboard (the key subset of virtio-input).
 *
 * WHY VIRTIO-INPUT AND NOT THE PS/2 CONTROLLER
 *   PS/2 needs an 8042 with two ports, a command interface, scancode translation
 *   and an IRQ -- and it is the thing every modern guest has a fallback for but
 *   nobody writes new drivers for. virtio-input is what QEMU exposes to Windows 11
 *   and Linux, it shares the transport we already have, and it is pollable. Same
 *   reasoning as virtio-blk over ATA.
 *
 * WHAT A GUEST SEES
 *   PCI 1af4:1041, class 0x09 (input) subclass 0x00, the same 16 KiB BAR as the
 *   block device with two regions we do not share: an *event* virtqueue (the guest
 *   hands us 8-byte buffers; we fill them with key events) and a *status* queue
 *   (the guest tells us the LED state; we consume and ignore it). Reading the
 *   device config gives the ID table the guest uses to label its input device:
 *
 *     0x00  u16  ID_BUSTYPE     0x03 = USB (virtio devices present as USB here)
 *     0x02  u16  ID_VENDOR      0x1AF4
 *     0x04  u16  ID_PRODUCT     0x0001
 *     0x06  u16  ID_VERSION     0x0001
 *     0x08  u16  ID_NAME        strsel, see below
 *     0x0A  u16  ID_SERIAL      strsel
 *     0x0C  u16  ID_DEVID       strsel
 *     0x0E  u16  ID_SIZE        (end of the ID block minus 0x0E)
 *     0x10  u8[] config        GET_CONFIG_SELECT + config space of this device
 *
 *   ID_NAME/ID_SERIAL are *selectors*, not pointers: the guest writes one into
 *   SELECT, then reads SIZE and streams STRING. A device that returns a pointer
 *   where the guest expects a selector sends it reading the wrong place, so the
 *   string table is a real, readable region here.
 *
 * THE EVENT QUEUE
 *   A key event is exactly 8 bytes: type(2) code(2) value(4), little endian.
 *   type 1 = EV_KEY, value 1 = press, 0 = release, 2 = autorepeat. Unlike the
 *   block device there is no header and no status byte: each descriptor in the
 *   chain is one buffer we fill, and the chain length is whatever the driver
 *   queued. An event is only written once the guest has made a buffer available,
 *   which is what keeps the device from writing memory nobody offered.
 *
 * WHERE THE KEYS COME FROM
 *   A VMM has no keyboard. main.c hands the device a byte stream (`--keys`), or
 *   reads keystrokes from the host terminal, and virtio_input_feed() turns each
 *   byte into a press + release. That is enough to prove delivery end to end, and
 *   it keeps input scripting out of the device.
 */

#define VIRTIO_PCI_DEV_INPUT     0x1041
#define VIRTIO_INPUT_CAP_VNDR    0x09

/* virtio-input config selectors and constants. */
#define VIRTIO_INPUT_CFG_ID      0x01   /* write to SELECT: read the ID block */
#define VIRTIO_INPUT_CFG_EV_BITS 0x11   /* EV_BITS: which event types exist  */
#define VIRTIO_INPUT_CFG_ABS_INFO 0x12

#define VIRTIO_INPUT_ID_BUSTYPE  0x03
#define VIRTIO_INPUT_ID_VENDOR   0x1AF4
#define VIRTIO_INPUT_ID_PRODUCT  0x0001
#define VIRTIO_INPUT_ID_VERSION  0x0001

/* Linux input event types and key codes we emit. A guest labels keys from these
 * numbers, so they come from the kernel's input-event-codes.h, not from us. */
#define VIRTIO_EV_SYN            0x00
#define VIRTIO_EV_KEY            0x01

#define VIRTIO_KEY_ENTER         28
#define VIRTIO_KEY_A             30
#define VIRTIO_KEY_D             32
#define VIRTIO_KEY_M             50
#define VIRTIO_KEY_X             45

struct virtio_input_event {
	uint16_t type;
	uint16_t code;
	uint32_t value;
};

/*
 * The string table a guest reads through SELECT/SIZE/STRING. ASCII, no NUL: the
 * virtio spec says a string is exactly SIZE bytes and the guest does not expect a
 * terminator. 
 */
struct virtio_input {
	struct virtio_dev vdev;

	uint8_t  cfg_select;      /* last value written to the select register */
	uint8_t  cfg_subsel;
	/* The string the guest selected, if any: NULL when SELECT names a region
	 * that is not a string (the ID block, EV_BITS). */
	const uint8_t *str;
	size_t   str_len;

	uint8_t  led_state;       /* last LED event the guest sent */

	uint32_t keys_sent;       /* press/release pairs delivered            */
	uint32_t events_sent;     /* individual events, including SYN          */
	uint32_t queue_full;      /* times the guest offered no buffer         */

	/* Keys queued but not yet handed to the guest, because it had no buffer
	 * available at the time. Delivered on the next doorbell. */
	uint8_t  pending[32];
	int      npending;

	/* How far into the four-event sequence (press, SYN, release, SYN) the key
	 * at pending[npending-1] has been delivered. A keypress can span several
	 * doorbells, so this has to survive between them. */
	int      pending_stage;
};

void virtio_input_init(struct virtio_input *vi);
void virtio_input_pci_device(struct virtio_input *vi, struct pci_device *pci);

/*
 * Queue one ASCII byte as a keypress. Returns 0 if it was accepted (immediately
 * delivered or buffered), -1 if unknown to the key map or the buffer is full.
 */
int virtio_input_feed(struct virtio_input *vi, char c);

/* Service the queues: called from the doorbell and from MMIO reads. */
extern const struct device_ops virtio_input_ops;

#endif /* VMMON_VIRTIO_INPUT_H */
