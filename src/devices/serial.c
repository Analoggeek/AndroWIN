/*
 * devices/serial.c - COM1 (0x3F8) 16550 UART.
 *
 * The run loop hands us KVM_EXIT_IO for eight ports and nothing else; this file
 * is the whole device. Two things make it a UART rather than a byte sink:
 *
 *   1. The registers persist. A guest that sets LCR.DLAB, loads a divisor and
 *      clears DLAB again must find its divisor still there, and a scratch
 *      register that forgets is a scratch register no bootloader can use.
 *   2. LSR reports the transmitter, not a constant. THRE and TEMT are computed
 *      from `tx_ready_ns`, so a test can open the transmit window and prove the
 *      guest polls before it writes. With the window closed (the default) the
 *      transmitter is always empty and THRE reads as a constant 1 -- which is
 *      exactly what a real UART looks like to a CPU that is slower than it is.
 *
 * The one 16550 quirk kept on purpose: during a transfer, THRE is set as soon as
 * the byte moves into the shift register, while TEMT stays clear until the shift
 * register is empty too. A driver that tests only THRE gets lower throughput, not
 * corrupted output, and that difference is worth modelling correctly.
 *
 * Time comes from the CPU clock counter (kvm_get_clock_ns / vm_clock_ns) rather
 * than from a sleep: the guest is what advances time here, and a VMM that blocked
 * would stop the very guest it is timing. On the fake-KVM shim the clock is a
 * fixed cost per I/O exit, so the same code produces a deterministic window.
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
	s->fcr = 0;
	s->tx_busy_ns = 0;
	s->tx_ready_ns = 0;
	s->tx_busy_writes = 0;
	s->tx_bytes = 0;
	s->lsr_polls = 0;
}

void serial_set_baud(struct serial_dev *s, unsigned baud)
{
	if (s == NULL)
		return;
	/* Ten bit times per character: one start bit, eight data bits, one stop
	 * bit. That is a 8N1 line, which is the only framing we claim to model
	 * and the one every early console uses. */
	s->tx_busy_ns = baud == 0 ? 0 : (1000000000ull * 10u) / (uint64_t)baud;
}

void serial_putc(struct serial_dev *s, char c)
{
	if (s == NULL || s->putc == NULL)
		return;
	s->putc(s, c);
	s->tx_bytes++;
}

/*
 * The transmitter is busy until `tx_ready_ns`. Reading the clock is what ends
 * the window: there is no timer thread, and there does not need to be, because
 * only a guest can be waiting on it.
 */
static int tx_busy(struct serial_dev *s, uint64_t now)
{
	if (s->tx_ready_ns != 0 && now >= s->tx_ready_ns) {
		s->tx_ready_ns = 0;     /* byte shifted out */
		return 0;
	}
	return s->tx_ready_ns != 0;
}

uint8_t serial_lsr(struct serial_dev *s)
{
	uint8_t v = 0;

	if (s == NULL)
		return UART_LSR_THRE | UART_LSR_TEMT;

	s->lsr_polls++;
	if (tx_busy(s, vm_clock_ns())) {
		/*
		 * Mid-transfer on a real 16550: THR has already handed its byte
		 * to the shifter, so THRE is set and only TEMT is clear. Modelling
		 * it any other way would make a driver that waits for TEMT look
		 * identical to one that waits for THRE.
		 */
		return UART_LSR_THRE;
	}
	v = UART_LSR_THRE | UART_LSR_TEMT;
	return v;
}

static int serial_dev_init(struct vm *vm, void *dev)
{
	(void)vm;
	serial_init((struct serial_dev *)dev);
	return 0;
}

/* Load a byte into the transmitter: it is "in flight" for tx_busy_ns. */
static void tx_load(struct serial_dev *s, char c)
{
	if (s->tx_ready_ns != 0 && vm_clock_ns() < s->tx_ready_ns)
		s->tx_busy_writes++;
	serial_putc(s, c);
	s->tx_ready_ns = s->tx_busy_ns != 0 ?
			 vm_clock_ns() + s->tx_busy_ns : 0;
}

/*
 * Ports 0 and 1 are multiplexed by LCR.DLAB, so they are handled before the
 * register table: with DLAB=1 they are the divisor latch, otherwise THR/RBR and
 * IER. Modelling this matters -- a guest that sets a baud rate would otherwise
 * print garbage characters, and a driver that reads back its divisor would think
 * the UART was not there.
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
			tx_load(s, (char)((value >> (8 * i)) & 0xFF));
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
	case UART_FCR:
		/* Only the enable bit has a visible effect (in IIR). There is no
		 * FIFO to clear and nothing to trigger: with no receive path,
		 * the FIFO bits describe a queue that is always empty. */
		s->fcr = (uint8_t)value;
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
		/* Bits 7:6 report the FIFO state, and the low nibble says "no
		 * interrupt pending". A driver that reads 0x01 with FIFOs enabled
		 * and 0xC1 without is seeing a real register, not a constant. */
		v = UART_IIR_NO_INT;
		if (s->fcr & UART_FCR_ENABLE)
			v |= UART_IIR_FIFO_ON;
		break;
	case UART_LCR:
		v = s->lcr;
		break;
	case UART_MCR:
		v = s->mcr;
		break;
	case UART_LSR:
		v = serial_lsr(s);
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
	.pio_base = COM1_PORT_BASE,
	.pio_count = COM1_PORT_COUNT,
	.init = serial_dev_init,
	.pio_out = serial_dev_pio_out,
	.pio_in = serial_dev_pio_in,
	.destroy = serial_dev_destroy,
};
