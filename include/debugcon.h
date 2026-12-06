#ifndef VMMON_DEBUGCON_H
#define VMMON_DEBUGCON_H

#include <stddef.h>

/*
 * debugcon.h - the QEMU/OVMF debug console on I/O port 0x402.
 *
 * Why a second debug port when 0xE9 already exists: 0xE9 is the emulator
 * convention, but OVMF's DebugLib is built against QEMU's debug console, which
 * is 0x402. They are different ports used by different firmware, and a VMM that
 * wants to say anything about a firmware boot has to speak the firmware's port.
 *
 * 0x402 matters far more here than 0xE9 did. Before the UEFI serial driver is
 * dispatched there is no console at all, so the debug console is the entire
 * evidence that the firmware is executing: the SEC/PEI phase's "Loading PEIM",
 * a PEIM's ASSERT, or the last thing printed before a triple fault all arrive
 * on this one byte-wide port.
 *
 * Output is line-buffered and prefixed "uefi-dbg:", distinctly from both
 * "dbgport:" (0xE9) and "serial:" so a log can be read without guessing which
 * channel a line came from.
 *
 * The port reads back 0xE9. That is not a status register: DebugLib's
 * DebugPortIsEnabled() gates every DEBUG print and every ASSERT explanation on
 * reading this port and getting 0xE9 back. A console that answers anything else
 * is silent by construction, so a firmware failure arrives with no message --
 * see the note in devices/debugcon.c.
 */

#define DEBUGCON_BASE 0x402
#define DEBUGCON_LINE_MAX 512

struct debugcon_dev {
	char line[DEBUGCON_LINE_MAX];
	size_t len;
	/* Not truncated-and-forgotten: a line longer than the buffer is emitted
	 * in pieces, and the count of pieces is reported at the end so a very
	 * long firmware line reads as long rather than as several lines. */
	unsigned overflow;
	unsigned long bytes;
	unsigned long lines;
};

extern const struct device_ops debugcon_ops;

void debugcon_init(struct debugcon_dev *d);

/* Number of bytes the guest has written to 0x402 so far. Used by tests and by
 * the run loop's end-of-run summary. */
unsigned long debugcon_byte_count(const struct debugcon_dev *d);

#endif /* VMMON_DEBUGCON_H */
