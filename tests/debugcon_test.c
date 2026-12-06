/*
 * tests/debugcon_test.c - unit test for devices/debugcon.c (port 0x402).
 *
 * Why a unit test when tests/run_tests.sh already runs a guest against the
 * device: the guest payload deliberately only uses byte-wide OUTs, because
 * tests/fakekvm.c does not model the 0x66 operand-size prefix. That leaves the
 * wide-store path unexercised end to end, and it is not a hypothetical path --
 * edk2's DebugLib writes "\r\n" as a single 16-bit store into the debug port when
 * the compiler folds it, and a device that only accepted size 1 would drop the
 * byte that ends every firmware line. Here we can call the handler directly with
 * any width.
 */
#include <stdio.h>
#include <string.h>

#include "debugcon.h"
#include "devices.h"

static int failures;
static int checks;

static void check(int cond, const char *what)
{
	checks++;
	if (!cond) {
		failures++;
		printf("FAIL  %s\n", what);
	}
}

/* The device logs through log.c; nothing here needs to read the log, because
 * the counters and the line buffer expose the same state. */
static void test_single_bytes(void)
{
	struct debugcon_dev d;

	debugcon_init(&d);
	debugcon_ops.pio_out(NULL, &d, 0x402, 1, 'h');
	debugcon_ops.pio_out(NULL, &d, 0x402, 1, 'i');
	check(d.bytes == 2, "two byte OUTs counted");
	check(d.len == 2, "two byte OUTs buffered, not yet flushed");
	check(d.lines == 0, "no line emitted before a newline");
	debugcon_ops.pio_out(NULL, &d, 0x402, 1, '\n');
	check(d.lines == 1, "newline flushed exactly one line");
	check(d.len == 0, "newline reset the buffer");
}

/* A 16-bit store of 0x0A0D must arrive as CR then LF -- low byte first. Getting
 * this backwards would print an empty-looking line and then a stray CR. */
static void test_wide_store(void)
{
	struct debugcon_dev d;

	debugcon_init(&d);
	debugcon_ops.pio_out(NULL, &d, 0x402, 1, 'x');
	debugcon_ops.pio_out(NULL, &d, 0x402, 2, 0x0A0D);
	check(d.bytes == 3, "a 16-bit OUT counted as two bytes");
	check(d.lines == 1, "a 16-bit CRLF store ended the line");
	check(d.len == 0, "the 16-bit store reset the buffer");
}

/* A 32-bit store is four characters in little-endian order. edk2 does this for a
 * short string that the compiler kept in one immediate. */
static void test_32bit_store(void)
{
	struct debugcon_dev d;

	debugcon_init(&d);
	/* "ab\n" in little-endian, with the fourth byte a harmless NUL. */
	debugcon_ops.pio_out(NULL, &d, 0x402, 4, 0x000A6261u);
	check(d.bytes == 4, "a 32-bit OUT counted as four bytes");
	check(d.lines == 1, "the newline inside the 32-bit store was honoured");
}

/* A line longer than the buffer must be emitted in fragments and counted as one
 * logical line, with the overflow reported -- not truncated away. Firmware
 * asserts put the file and line number at the end, which truncation would eat. */
static void test_long_line(void)
{
	struct debugcon_dev d;
	size_t i;

	debugcon_init(&d);
	for (i = 0; i < DEBUGCON_LINE_MAX * 2; i++)
		debugcon_ops.pio_out(NULL, &d, 0x402, 1, 'A');
	debugcon_ops.pio_out(NULL, &d, 0x402, 1, '\n');
	check(d.bytes == DEBUGCON_LINE_MAX * 2 + 1,
	      "every byte of an over-long line was counted");
	check(d.overflow >= 1, "an over-long line reported at least one fragment");
	check(d.len == 0, "the over-long line was flushed at its newline");
}

/*
 * 0x402 reads back 0xE9.
 *
 * Not a status register -- a presence check. OVMF's DebugLib gates every
 * DEBUG print, and the explanation an ASSERT prints before halting, on
 * DebugPortIsEnabled(), which returns true only when this port reads 0xE9.
 * A console that answers 0xFF is silent by construction: the firmware then
 * fails with no message at all, which is indistinguishable from a hang.
 */
static void test_read(void)
{
	uint32_t v;

	v = debugcon_ops.pio_in(NULL, NULL, 0x402, 1);
	check((v & 0xFF) == 0xE9, "reading 0x402 returns 0xE9, the debug-port marker");
}

/* A destroy with a partial line pending must flush it: the last thing the
 * firmware printed is the most interesting thing in the log. */
static void test_destroy_flushes(void)
{
	struct debugcon_dev d;

	debugcon_init(&d);
	debugcon_ops.pio_out(NULL, &d, 0x402, 1, 'z');
	debugcon_ops.destroy(NULL, &d);
	check(d.len == 0, "a pending partial line was flushed on destroy");
}

/* The device owns exactly one port. If it claimed a window, it would answer
 * accesses meant for whatever else lives at that address. */
static void test_window(void)
{
	check(debugcon_ops.pio_count == 1, "debugcon claims exactly one port");
	check(debugcon_ops.pio_base == 0x402, "debugcon claims port 0x402");
	check(debugcon_ops.mmio_size == 0, "debugcon has no MMIO window");
}

int main(void)
{
	test_single_bytes();
	test_wide_store();
	test_32bit_store();
	test_long_line();
	test_read();
	test_destroy_flushes();
	test_window();

	printf("%d checks, %d failure(s)\n", checks, failures);
	return failures == 0 ? 0 : 1;
}
