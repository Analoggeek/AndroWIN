#ifndef VMMON_DEVICES_H
#define VMMON_DEVICES_H

#include <stdint.h>

/*
 * devices.h - the only interface between the run loop and emulated hardware.
 *
 * A device is anything the guest can touch that is not raw CPU/RAM: the serial
 * console, PIT/PIC helpers, later virtio and the framebuffer. The run loop
 * dispatches KVM_EXIT_IO / KVM_EXIT_MMIO here and never knows what the device
 * actually is, so adding hardware never touches vm.c.
 */

struct vm; /* defined in vm.h */

struct device_ops {
	const char *name;

	/* Called once at setup, in registration order. 0 ok, <0 errno-ish. */
	int  (*init)(struct vm *vm, void *dev);

	/* Guest wrote `value` to `port`; width is 1, 2 or 4 bytes. */
	void (*pio_out)(struct vm *vm, void *dev,
			uint16_t port, int width, uint32_t value);

	/* Guest read `port`. Return the value the guest should see. */
	uint32_t (*pio_in)(struct vm *vm, void *dev,
			   uint16_t port, int width);

	/* Called on teardown, reverse order of init. */
	void (*destroy)(struct vm *vm, void *dev);
};

#endif /* VMMON_DEVICES_H */
