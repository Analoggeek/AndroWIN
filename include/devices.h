#ifndef VMMON_DEVICES_H
#define VMMON_DEVICES_H

/*
 * devices.h - registry for emulated devices.
 *
 * A device is anything the guest can touch that is not raw CPU/RAM: the serial
 * console, the legacy 8250/16550 UART, PIT, PIC/APIC helpers, later virtio.
 *
 * The VMM talks to devices only through this vtable, so adding a device never
 * requires touching the main loop.
 */

struct vm; /* forward decl, defined once memory/vcpu exist (milestone 1+) */

struct device_ops {
	const char *name;

	/* Called once at VM setup. Return 0 on success, negative errno on error. */
	int  (*init)(struct vm *vm, void *dev);

	/* Guest wrote to `port`. Width in bytes: 1, 2 or 4. */
	void (*pio_out)(struct vm *vm, void *dev,
			uint16_t port, int width, uint32_t value);

	/* Guest read from `port`. Returns the value the guest should see. */
	uint32_t (*pio_in)(struct vm *vm, void *dev,
			   uint16_t port, int width);

	/* Called on VM teardown, reverse order of init. */
	void (*destroy)(struct vm *vm, void *dev);
};

#endif /* VMMON_DEVICES_H */
