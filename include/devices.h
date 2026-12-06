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

	/*
	 * Optional memory-mapped window (PCI BARs, later the framebuffer).
	 * The run loop hands every KVM_EXIT_MMIO inside [mmio_base, +mmio_size)
	 * to this device and never looks at the address itself. A zero size
	 * means "this device has no MMIO window".
	 */
	uint64_t mmio_base;
	uint64_t mmio_size;

	/*
	 * Optional: the address a PCI function's BAR ended up at. The bridge
	 * calls this before routing an access, so a device that decodes by
	 * offset always knows where its window starts -- two functions of the
	 * same type each get their own base, and neither can assume a constant.
	 */
	void (*set_bar)(void *dev, uint64_t base);

	/*
	 * The I/O port window this device answers for, or (0, 0) for "none".
	 *
	 * Without it the run loop has to hand every port access to every device,
	 * and the last device that returns a value wins -- which is how a UART
	 * read of the divisor latch came back as 0xFF from an unrelated device
	 * that owned a different port. A device that claims a window owns it; the
	 * run loop asks nobody else.
	 */
	uint16_t pio_base;
	uint16_t pio_count;

	/* Called once at setup, in registration order. 0 ok, <0 errno-ish. */
	int  (*init)(struct vm *vm, void *dev);

	/* Guest wrote `value` to `port`; width is 1, 2 or 4 bytes. */
	void (*pio_out)(struct vm *vm, void *dev,
			uint16_t port, int width, uint32_t value);

	/* Guest read `port`. Return the value the guest should see. */
	uint32_t (*pio_in)(struct vm *vm, void *dev,
			   uint16_t port, int width);

	/*
	 * MMIO access at `addr` (which is inside this device's window). `width`
	 * is 1, 2, 4 or 8. `mmio_read` returns the value the guest should see;
	 * `mmio_write` is given the value the guest stored.
	 */
	uint32_t (*mmio_read)(struct vm *vm, void *dev, uint64_t addr,
			      int width);
	void (*mmio_write)(struct vm *vm, void *dev, uint64_t addr, int width,
			   uint32_t value);

	/*
	 * A legacy IRQ this device drives, or -1 for none.
	 *
	 * KVM's in-kernel irqchip is raised one line at a time, so a device
	 * that can interrupt the guest has to name the line it is wired to.
	 * The run loop polls `irq_pending` after every exit and raises this
	 * line when it is set, then clears the flag. Interrupt numbers are
	 * ISA lines: 1 is the PS/2 keyboard, 4 is COM1.
	 *
	 * This is deliberately not a callback the device calls: a device that
	 * invoked KVM itself would run inside another device's exit handler,
	 * and the guest would take the interrupt while it was still in the
	 * middle of the instruction that caused it.
	 */
	int irq;
	int (*irq_pending)(void *dev);
	void (*irq_clear)(void *dev);

	/*
	 * Called once per run-loop iteration, between exits.
	 *
	 * A scripted input device -- one with no host behind it -- produces its
	 * bytes here rather than at startup, because when a byte may arrive is
	 * part of what it emulates. NULL for devices that have nothing to do
	 * between exits.
	 */
	void (*pump)(void *dev);

	/* Called on teardown, reverse order of init. */
	void (*destroy)(struct vm *vm, void *dev);
};

#endif /* VMMON_DEVICES_H */
