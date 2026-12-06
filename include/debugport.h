#ifndef VMMON_DEBUGPORT_H
#define VMMON_DEBUGPORT_H

#include <stddef.h>

/*
 * debugport.h - the "port 0xE9" debug console.
 *
 * Port 0xE9 is not real hardware. It is a de-facto convention (Bochs, QEMU,
 * VirtualBox, and Windows' bootmgr debug output) where a guest writes a byte and
 * the VMM prints it. It costs eight lines to implement and it is the only
 * channel that still works when the serial device model itself is suspect.
 *
 * Output goes to the host log (stderr) as complete lines, prefixed "dbgport:",
 * so guest debug output can never be confused with guest console output.
 */

#define DEBUGPORT_BASE 0xE9
#define DEBUGPORT_LINE_MAX 256

struct debugport_dev {
	char line[DEBUGPORT_LINE_MAX];
	size_t len;
};

extern const struct device_ops debugport_ops;

void debugport_init(struct debugport_dev *d);

#endif /* VMMON_DEBUGPORT_H */
