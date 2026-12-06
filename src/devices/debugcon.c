/*
 * devices/debugcon.c - OVMF/QEMU debug console on I/O port 0x402.
 *
 * A single write-only byte port. There is no read side: OVMF only ever writes,
 * and answering a read with 0xFF keeps a confused guest from spinning on a
 * value that looks like "device ready".
 *
 * Line buffering is the same policy as devices/debugport.c, with one difference:
 * the buffer is larger (firmware DEBUG lines are long) and an over-long line is
 * flushed as a fragment rather than discarded, so nothing the firmware says is
 * ever silently lost.
 */
#include <string.h>

#include "debugcon.h"
#include "log.h"
#include "vm.h"

void debugcon_init(struct debugcon_dev *d)
{
	if (d == NULL)
		return;
	d->len = 0;
	d->line[0] = '\0';
	d->overflow = 0;
	d->bytes = 0;
	d->lines = 0;
}

unsigned long debugcon_byte_count(const struct debugcon_dev *d)
{
	return d == NULL ? 0 : d->bytes;
}

static void flush_line(struct debugcon_dev *d, int forced)
{
	size_t n = d->len;

	/* Firmware DEBUG macros end their lines with \r\n; drop the \r so the
	 * host log does not show \r\n as a blank line. */
	if (n > 0 && d->line[n - 1] == '\r')
		n--;
	d->line[n] = '\0';
	if (n > 0) {
		if (forced)
			log_info("uefi-dbg: %s [+]", d->line);
		else
			log_info("uefi-dbg: %s", d->line);
		d->lines++;
	}
	d->len = 0;
}

static void debugcon_putc(struct debugcon_dev *d, char c)
{
	if (c == '\n') {
		flush_line(d, 0);
		return;
	}
	if (d->len + 1 >= sizeof(d->line)) {
		/*
		 * Flush and keep going rather than dropping the rest of the
		 * line: firmware asserts carry the file and line number at the
		 * end, which is exactly the part a truncated line would lose.
		 */
		d->overflow++;
		flush_line(d, 1);
	}
	d->line[d->len++] = c;
}

static int debugcon_dev_init(struct vm *vm, void *dev)
{
	(void)vm;
	debugcon_init((struct debugcon_dev *)dev);
	return 0;
}

static void debugcon_dev_pio_out(struct vm *vm, void *dev, uint16_t port,
				 int width, uint32_t value)
{
	struct debugcon_dev *d = dev;
	int i;

	(void)vm;
	if (port != DEBUGCON_BASE)
		return;
	/*
	 * Width can legitimately be more than one: a compiler is free to fold
	 * consecutive byte stores into one wider store into the debug port, and
	 * OVMF's DebugLib does exactly that for its line-feed pair. Emit every
	 * byte in little-endian order, which is the order they were stored.
	 */
	for (i = 0; i < width; i++) {
		d->bytes++;
		debugcon_putc(d, (char)((value >> (8 * i)) & 0xFF));
	}
}

static uint32_t debugcon_dev_pio_in(struct vm *vm, void *dev, uint16_t port,
				    int width)
{
	(void)vm;
	(void)dev;
	(void)port;
	(void)width;
	/*
	 * The debug console reads back 0xE9. It is not a status register and
	 * nothing polls it for readiness -- it is a presence check, and the
	 * value is the first byte of the `out 0xE9, al` debug-port
	 * instruction this console stands in for.
	 *
	 * Returning 0xFF here is what a "write-only, nothing there" device
	 * does, and it is why OVMF printed nothing at all. Its DebugLib gates
	 * every DEBUG output on DebugPortIsEnabled(), which reads this port
	 * and returns `read == 0xE9`. With 0xFF the check is false, so debug
	 * output is suppressed *and* an ASSERT prints no explanation before
	 * halting -- the firmware deadlooped inside DXE having said nothing,
	 * which looks exactly like a decoding bug and is not one.
	 */
	return 0xE9;
}

static void debugcon_dev_destroy(struct vm *vm, void *dev)
{
	struct debugcon_dev *d = dev;

	(void)vm;
	if (d == NULL)
		return;
	if (d->len > 0)
		flush_line(d, 0);
	if (d->overflow > 0)
		log_debug("uefi-dbg: %lu byte(s) in %lu line(s), %u over-long "
			  "fragment(s)", d->bytes, d->lines, d->overflow);
	else if (d->bytes > 0)
		log_debug("uefi-dbg: %lu byte(s) in %lu line(s)", d->bytes,
			  d->lines);
}

const struct device_ops debugcon_ops = {
	.name = "debugcon-0x402",
	/* Exactly one port. Claiming a window is what stops the run loop from
	 * offering 0x402 to every other device as well. */
	.pio_base = DEBUGCON_BASE,
	.pio_count = 1,
	.init = debugcon_dev_init,
	.pio_out = debugcon_dev_pio_out,
	.pio_in = debugcon_dev_pio_in,
	.destroy = debugcon_dev_destroy,
};
