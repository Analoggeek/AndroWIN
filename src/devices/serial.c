/*
 * devices/serial.c - COM1 (0x3F8) 16550 UART, milestone 1 subset.
 *
 * Why a UART first: it needs 8 I/O ports and no interrupt controller, no
 * framebuffer, no PCI. It is also the one device that keeps working across
 * every later stage (SeaBIOS debug, Linux earlycon, Windows bootmgr debug),
 * so the effort is never thrown away.
 *
 * Register semantics implemented:
 *   THR (0, w)  byte -> putc sink (stdout)
 *   RBR (0, r)  0 (no host input yet)
 *   IER (1)     stored; interrupts are not wired up yet
 *   IIR (2, r)  0x01 "no interrupt pending" (must be non-zero)
 *   FCR (2, w)  accepted and ignored
 *   LCR (3)     stored; DLAB selects divisor latches
 *   MCR (4)     stored, loopback ignored
 *   LSR (5, r)  THRE|TEMT always set: we never block the guest
 *   MSR (6, r)  0
 *   SCR (7)     scratch register
 */
#include <stdio.h>

#include "log.h"
#include "serial.h"
#include "vm.h"

static void stdout_putc(struct serial_dev *s, char c)
{
	(void)s;
	/* Write immediately: a guest that HLTs right after the last byte must
	 * still get its output flushed, even if we later abort. */
	fputc(c, stdout);
	fflush(stdout);
}

void serial_init(struct serial_dev *s)
{
	if (s == NULL)
		return;
	s->putc = stdout_putc;
	s->ier = 0;
	s->lcr = 0;
	s->mcr = 0;
	s->scr = 0;
	s->dll = 0;
	s->dlm = 0;
	s->tx_bytes = 0;
}

void serial_putc(struct serial_dev *s, char c)
{
	if (s == NULL || s->putc == NULL)
		return;
	s->putc(s, c);
	s->tx_bytes++;
}

static int serial_dev_init(struct vm *vm, void *dev)
{
	(void)vm;
	serial_init((struct serial_dev *)dev);
	return 0;
}

/*
 * Ports 0 and 1 are multiplexed by LCR.DLAB, so they are handled before the
 * register table: with DLAB=1 they are the divisor latch, otherwise THR/RBR and
 * IER. Modelling this matters -- a guest that sets a baud rate would otherwise
 * print garbage characters.
 */
static void serial_dev_pio_out(struct vm *vm, void *dev, uint16_t port,
			       int width, uint32_t value)
{
	struct serial_dev *s = dev;
	uint16_t off;
	int i;

	(void)vm;
	if (port < COM1_PORT_BASE || port >= COM1_PORT_BASE + COM1_PORT_COUNT)
		return;
	off = (uint16_t)(port - COM1_PORT_BASE);

	if (off == UART_THR) {
		if (s->lcr & UART_LCR_DLAB) {
			s->dll = (uint8_t)value;
			return;
		}
		/* A multi-byte OUT to the THR writes every byte; x86 allows it. */
		for (i = 0; i < width; i++)
			serial_putc(s, (char)((value >> (8 * i)) & 0xFF));
		return;
	}
	if (off == UART_IER) {
		if (s->lcr & UART_LCR_DLAB)
			s->dlm = (uint8_t)value;
		else
			s->ier = (uint8_t)value;
		return;
	}

	switch (off) {
	case UART_FCR: /* FIFO control: nothing to model, we never block */
		break;
	case UART_LCR:
		s->lcr = (uint8_t)value;
		break;
	case UART_MCR:
		s->mcr = (uint8_t)value;
		break;
	case UART_SCR:
		s->scr = (uint8_t)value;
		break;
	default:
		log_debug("serial: out 0x%03x width %d value 0x%x ignored",
			  port, width, value);
		break;
	}
}

static uint32_t serial_dev_pio_in(struct vm *vm, void *dev, uint16_t port,
				  int width)
{
	struct serial_dev *s = dev;
	uint16_t off;
	uint32_t v = 0;

	(void)vm;
	if (port < COM1_PORT_BASE || port >= COM1_PORT_BASE + COM1_PORT_COUNT)
		return 0;
	off = (uint16_t)(port - COM1_PORT_BASE);

	switch (off) {
	case UART_RBR:
		/* No host->guest input path yet; with DLAB set this is DLL. */
		v = (s->lcr & UART_LCR_DLAB) ? s->dll : 0;
		break;
	case UART_IER:
		v = (s->lcr & UART_LCR_DLAB) ? s->dlm : s->ier;
		break;
	case UART_IIR:
		v = 0x01; /* "no interrupt pending" */
		break;
	case UART_LCR:
		v = s->lcr;
		break;
	case UART_MCR:
		v = s->mcr;
		break;
	case UART_LSR:
		v = UART_LSR_THRE | UART_LSR_TEMT;
		break;
	case UART_MSR:
		v = 0;
		break;
	case UART_SCR:
		v = s->scr;
		break;
	default:
		v = 0;
		break;
	}

	if (width == 2)
		return v & 0xFFFF;
	if (width == 4)
		return v;
	return v & 0xFF;
}

static void serial_dev_destroy(struct vm *vm, void *dev)
{
	(void)vm;
	(void)dev;
}

const struct device_ops serial_ops = {
	.name = "serial-16550",
	.init = serial_dev_init,
	.pio_out = serial_dev_pio_out,
	.pio_in = serial_dev_pio_in,
	.destroy = serial_dev_destroy,
};
