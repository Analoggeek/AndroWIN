#ifndef VMMON_SERIAL_H
#define VMMON_SERIAL_H

#include <stdint.h>

#include "devices.h"

/*
 * serial.h - 16550-compatible UART on COM1, I/O base 0x3F8, 8 ports.
 *
 * WHAT IS MODELLED
 *   THR (0, w)  transmit holding register -- a real one-byte register with a
 *               transmitter behind it, not a pass-through to stdout
 *   RBR (0, r)  receive buffer, always empty (no host input path yet)
 *   IER (1)     interrupt enable, stored; no IRQ line is routed, so the bits
 *               are visible but no interrupt is ever raised
 *   IIR (2, r)  "no interrupt pending" (0x01), "FIFOs enabled" once FCR asks
 *   FCR (2, w)  FIFO enable bit honoured in IIR; there is no FIFO to clear
 *   LCR (3)     stored, DLAB selects the divisor latch
 *   MCR (4)     stored; the OUT2 loopback is not modelled
 *   LSR (5, r)  DR/THRE/TEMT computed from the transmitter state
 *   MSR (6, r)  0 (no modem lines)
 *   SCR (7)     scratch, reads back what was written
 *   DLL/DLM     divisor latch, visible but not used for timing
 *
 * LSR IS COMPUTED, NOT CONSTANT -- with one deliberate exception.
 *   The transmitter is empty whenever no byte is in flight, so THRE/TEMT are
 *   set on every read except the one that lands inside the transmit window.
 *   The window is normally zero (nothing is in flight), which is what makes
 *   THRE look constant to a guest; `tx_busy_ns` can open it so a test can
 *   insist that a driver really polls LSR instead of writing blind.
 *
 *   TEMT is kept at the real 16550 quirk on purpose: it reports the shift
 *   register only, so during a one-byte transfer it drops while THRE stays set
 *   -- THRE means "the holding register is free", which it is the moment the
 *   byte moves into the shifter.
 *
 * WHY A UART AT ALL
 *   It needs 8 I/O ports and no interrupt controller, no framebuffer, no PCI.
 *   It is also the one device that keeps working across every later stage
 *   (SeaBIOS debug, Linux earlycon, Windows bootmgr debug), so the effort is
 *   never thrown away.
 */

#define COM1_PORT_BASE  0x3F8
#define COM1_PORT_COUNT 8

/* Register offsets from the base port */
#define UART_RBR 0 /* receive buffer      (read, DLAB=0) */
#define UART_THR 0 /* transmit holding    (write, DLAB=0) */
#define UART_IER 1 /* interrupt enable                  */
#define UART_IIR 2 /* interrupt identity  (read)        */
#define UART_FCR 2 /* fifo control        (write)       */
#define UART_LCR 3 /* line control                      */
#define UART_MCR 4 /* modem control                     */
#define UART_LSR 5 /* line status                       */
#define UART_MSR 6 /* modem status                      */
#define UART_SCR 7 /* scratch                           */
#define UART_DLL 0 /* divisor latch low   (DLAB=1)      */
#define UART_DLM 1 /* divisor latch high  (DLAB=1)      */

#define UART_LCR_DLAB 0x80

#define UART_FCR_ENABLE 0x01 /* FCR bit 0: enable the FIFOs */

#define UART_IIR_NO_INT   0x01 /* no interrupt pending          */
#define UART_IIR_FIFO_ON  0xC0 /* FIFOs enabled (bits 7:6)      */

#define UART_LSR_DR   0x01 /* data ready              */
#define UART_LSR_THRE 0x20 /* tx holding empty        */
#define UART_LSR_TEMT 0x40 /* tx shift register empty */

struct serial_dev {
	void (*putc)(struct serial_dev *s, char c); /* sink: stdout or log */
	uint8_t ier;
	uint8_t lcr;
	uint8_t mcr;
	uint8_t scr;
	uint8_t dll;
	uint8_t dlm;
	uint8_t fcr;

	/*
	 * The transmit window, in nanoseconds of guest time. 0 means "the byte
	 * left the instant it arrived", which is the default because a UART
	 * faster than the CPU cannot be observed; a non-zero value holds THRE
	 * and TEMT clear for that long after each THR write.
	 */
	uint64_t tx_busy_ns;    /* ns per byte at the configured line rate */
	uint64_t tx_ready_ns;   /* when the current byte finishes, 0 = idle */
	int      tx_busy_writes; /* THR writes made while the window was open */

	unsigned long tx_bytes; /* for stats, and so tests can assert >0 */
	unsigned long lsr_polls; /* LSR reads: a driver that polls shows up here */
};

extern const struct device_ops serial_ops;

void serial_init(struct serial_dev *s);
void serial_putc(struct serial_dev *s, char c);

/*
 * Line rate. 0 (the default) means "infinitely fast": the transmitter is always
 * empty and THRE reads as a constant, which is how a real UART looks to a CPU
 * slower than it is. Any other value holds each byte in the transmitter for ten
 * bit times -- start bit, eight data bits, stop bit -- so a guest that writes
 * without polling LSR loses characters and a guest that polls never does.
 */
void serial_set_baud(struct serial_dev *s, unsigned baud);

/* Current LSR, computed from the transmitter state. */
uint8_t serial_lsr(struct serial_dev *s);

#endif /* VMMON_SERIAL_H */
