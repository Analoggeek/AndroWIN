#ifndef VMMON_SERIAL_H
#define VMMON_SERIAL_H

#include <stdint.h>

#include "devices.h"

/*
 * serial.h - 16550-compatible UART on COM1, I/O base 0x3F8.
 *
 * Milestone 1 implements "just enough UART": THR (writes go to stdout) and LSR
 * (always reports "transmitter empty"). No interrupts, no FIFO, no receive
 * path yet -- enough for both our test payload and later real bootloaders,
 * which poll LSR before writing.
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
	unsigned long tx_bytes; /* for stats, and so tests can assert >0 */
};

extern const struct device_ops serial_ops;

void serial_init(struct serial_dev *s);
void serial_putc(struct serial_dev *s, char c);

#endif /* VMMON_SERIAL_H */
