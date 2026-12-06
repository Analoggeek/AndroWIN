/*
 * devices/debugport.c - guest debug console on I/O port 0xE9.
 *
 * Line-buffered on purpose: one guest "printf" arrives as many single-byte
 * OUTs, and logging each byte separately would both flood the log and split
 * messages mid-word. Bytes are flushed when a newline arrives or the buffer is
 * full, so a guest that dies mid-line still loses nothing important.
 */
#include <string.h>

#include "debugport.h"
#include "log.h"
#include "vm.h"

void debugport_init(struct debugport_dev *d)
{
	if (d == NULL)
		return;
	d->len = 0;
	d->line[0] = '\0';
}

static void flush_line(struct debugport_dev *d)
{
	/* Trim a trailing CR so CRLF guests do not print a stray blank line. */
	size_t n = d->len;

	if (n > 0 && d->line[n - 1] == '\r')
		n--;
	d->line[n] = '\0';
	if (n > 0)
		log_info("dbgport: %s", d->line);
	d->len = 0;
}

static void debugport_putc(struct debugport_dev *d, char c)
{
	if (d == NULL)
		return;
	if (c == '\n') {
		flush_line(d);
		return;
	}
	if (d->len + 1 >= sizeof(d->line)) {
		flush_line(d);
		return;
	}
	d->line[d->len++] = c;
}

static int debugport_dev_init(struct vm *vm, void *dev)
{
	(void)vm;
	debugport_init((struct debugport_dev *)dev);
	return 0;
}

static void debugport_dev_pio_out(struct vm *vm, void *dev, uint16_t port,
				  int width, uint32_t value)
{
	struct debugport_dev *d = dev;
	int i;

	(void)vm;
	if (port != DEBUGPORT_BASE)
		return;
	/* A multi-byte OUT is legal; emit every byte in order. */
	for (i = 0; i < width; i++)
		debugport_putc(d, (char)((value >> (8 * i)) & 0xFF));
}

static uint32_t debugport_dev_pio_in(struct vm *vm, void *dev, uint16_t port,
				     int width)
{
	(void)vm;
	(void)dev;
	(void)port;
	(void)width;
	return 0;
}

static void debugport_dev_destroy(struct vm *vm, void *dev)
{
	struct debugport_dev *d = dev;

	(void)vm;
	/* Flush a partial line: the guest's last debug write must not vanish. */
	if (d != NULL && d->len > 0)
		flush_line(d);
}

const struct device_ops debugport_ops = {
	.name = "debugport-0xe9",
	/* One byte, port 0xE9, and nothing else. A device that claims no window
	 * is offered every port access, so the bridge, the UART and this port
	 * would all answer COM1 reads and the last one would win. */
	.pio_base = DEBUGPORT_BASE,
	.pio_count = 1,
	.init = debugport_dev_init,
	.pio_out = debugport_dev_pio_out,
	.pio_in = debugport_dev_pio_in,
	.destroy = debugport_dev_destroy,
};
