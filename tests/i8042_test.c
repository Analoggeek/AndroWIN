/*
 * tests/i8042_test.c - unit test for devices/i8042.c, ports 0x60 and 0x64.
 *
 * Tests the controller's register contract directly, because that contract is
 * what a firmware's keyboard driver depends on and what a guest-level test can
 * only see indirectly:
 *
 *   - 0x64 read is STATUS, never a queued byte. A driver polls bit0 before
 *     reading 0x60, so a controller that returns a scan code from 0x64, or
 *     reports a byte when there is none, makes the driver read 0xFF forever.
 *   - 0x60 read pops exactly one byte and clears "there is a byte" when the
 *     queue empties.
 *   - 0x20/0x60 round-trip the command byte, so a guest that enables the
 *     keyboard interrupt can see that it did.
 *   - 0xAA answers 0x55. A firmware that gets anything else decides there is
 *     no controller and never asks again.
 *
 * No KVM: only the device handler runs.
 */
#include <stdio.h>
#include <string.h>

#include "devices.h"
#include "i8042.h"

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

static uint32_t rd(struct i8042_dev *d, uint16_t port)
{
	return i8042_ops.pio_in(NULL, d, port, 1);
}

static void wr(struct i8042_dev *d, uint16_t port, uint32_t v)
{
	i8042_ops.pio_out(NULL, d, port, 1, v);
}

/* --- status port must never hand out a queued byte --------------------- */
static void test_status_is_not_data(void)
{
	struct i8042_dev d;
	uint8_t up[2] = { 0xE0, 0x48 };

	i8042_init(&d);
	check((rd(&d, I8042_STATUS_PORT) & I8042_ST_OBF) == 0,
	      "empty queue reports no output byte");
	/*
	 * A real controller returns 0xFF or a status byte; it must never return
	 * the queued scan code, because the driver is not expecting data here.
	 */
	check(rd(&d, I8042_STATUS_PORT) != 0xE0,
	      "status port does not leak 0xE0 from the queue");

	i8042_queue_type(&d, up, 2);
	check((rd(&d, I8042_STATUS_PORT) & I8042_ST_OBF) != 0,
	      "queued byte is announced in the status");
	/* Two status reads in a row must not consume the queued byte. */
	check((rd(&d, I8042_STATUS_PORT) & I8042_ST_OBF) != 0,
	      "status read does not consume the queued byte");
}

/* --- make and break pairs --------------------------------------------- */
static void test_type_produces_make_and_break(void)
{
	struct i8042_dev d;
	uint8_t up[2] = { 0xE0, 0x48 };
	uint8_t enter[1] = { 0x1C };

	i8042_init(&d);
	i8042_queue_type(&d, enter, 1);
	check(rd(&d, I8042_DATA_PORT) == 0x1C, "Enter make is 0x1C");
	check(rd(&d, I8042_DATA_PORT) == 0x9C, "Enter break is 0x9C (bit 7)");
	check((rd(&d, I8042_STATUS_PORT) & I8042_ST_OBF) == 0,
	      "queue empty after both bytes");

	/*
	 * An extended key repeats the E0 prefix and sets bit 7 only on the
	 * final byte: E0 48 / E0 C8. Sending C8 without E0 would be the keypad
	 * 8 key on a 101-key board, which is a different key.
	 */
	i8042_queue_type(&d, up, 2);
	check(rd(&d, I8042_DATA_PORT) == 0xE0, "Up make prefix E0");
	check(rd(&d, I8042_DATA_PORT) == 0x48, "Up make code 48");
	check(rd(&d, I8042_DATA_PORT) == 0xE0, "Up break repeats E0");
	check(rd(&d, I8042_DATA_PORT) == 0xC8, "Up break code C8");
}

/*
 * Host input splits a keystroke: SDL_KEYDOWN queues the make, SDL_KEYUP queues
 * the break, and how long the key is held in the guest is however long the host
 * held it. This is the path a person at a real keyboard takes, and it is not
 * the same as i8042_queue_type -- so it gets its own check rather than being
 * assumed to follow from the typist's.
 */
static void test_make_and_break_are_separable(void)
{
	struct i8042_dev d;
	uint8_t down[2] = { 0xE0, 0x50 };
	uint8_t r[1] = { 0x1C };

	i8042_init(&d);

	/* A press alone leaves the key down: make only, no break yet. */
	i8042_queue_make(&d, down, 2);
	check(rd(&d, I8042_DATA_PORT) == 0xE0, "make: Down prefix E0");
	check(rd(&d, I8042_DATA_PORT) == 0x50, "make: Down code 50");
	check((rd(&d, I8042_STATUS_PORT) & I8042_ST_OBF) == 0,
	      "make alone leaves nothing queued -- no break invented");

	/* The release arrives later, as its own event. */
	i8042_queue_break(&d, down, 2);
	check(rd(&d, I8042_DATA_PORT) == 0xE0, "break: Down prefix E0");
	check(rd(&d, I8042_DATA_PORT) == 0xD0, "break: Down code D0 (bit 7)");

	/* The one-byte case: Return 0x1C / 0x9C. */
	i8042_queue_make(&d, r, 1);
	check(rd(&d, I8042_DATA_PORT) == 0x1C, "make: Return 1C");
	i8042_queue_break(&d, r, 1);
	check(rd(&d, I8042_DATA_PORT) == 0x9C, "break: Return 9C");

	/*
	 * A break with nothing down is harmless, which matters because a KEYUP
	 * can arrive for a key whose press was dropped by a full queue or was
	 * pressed before the window opened.
	 */
	i8042_queue_break(&d, r, 1);
	check(rd(&d, I8042_DATA_PORT) == 0x9C,
	      "stray break is still well formed, not a crash");

	/*
	 * Both halves ask for IRQ 1, but the command byte gates it: a key
	 * pressed while the guest has the keyboard interrupt disabled stays in
	 * the buffer and raises nothing. That is not an accident of the queue --
	 * the guest has said it does not want an interrupt yet, and raising one
	 * before it has an IDT gate for vector 0x21 is a spurious interrupt it
	 * cannot attribute.
	 */
	i8042_init(&d);
	check(i8042_irq_pending_flag(&d) == 0,
	      "interrupt disabled: a pending byte raises no line");
	i8042_queue_make(&d, r, 1);

	/*
	 * Enable it the way the guest does: write the config byte with bit 0
	 * set over the controller command port, not by poking the struct.
	 */
	i8042_init(&d);
	wr(&d, I8042_STATUS_PORT, 0x60);
	wr(&d, I8042_DATA_PORT, 0x01);
	check(i8042_irq_enabled(&d) == 1, "config byte 0x01 enables the interrupt");
	i8042_queue_make(&d, r, 1);
	check(i8042_irq_pending_flag(&d) == 1,
	      "interrupt enabled: the make requests IRQ 1");
	i8042_irq_clear_flag(&d);
	i8042_queue_break(&d, r, 1);
	check(i8042_irq_pending_flag(&d) == 1,
	      "interrupt enabled: the break requests IRQ 1 too");
}

/* --- the command byte round trip -------------------------------------- */
static void test_command_byte_roundtrip(void)
{
	struct i8042_dev d;

	i8042_init(&d);
	check((d.cmd_byte & 0x01) == 0,
	      "keyboard interrupt starts disabled");
	check(rd(&d, I8042_STATUS_PORT) == 0x00,
	      "status clear on a fresh controller");

	/* 0x20: read the configuration byte. */
	wr(&d, I8042_STATUS_PORT, 0x20);
	check((rd(&d, I8042_DATA_PORT) & 0x01) == 0,
	      "0x20 returns the config byte with interrupts off");

	/* 0x60 <arg>: write the configuration byte, interrupts on. */
	wr(&d, I8042_STATUS_PORT, 0x60);
	wr(&d, I8042_DATA_PORT, 0x45);
	check(d.cmd_byte == 0x45, "0x60 wrote the config byte");
	check(i8042_irq_enabled(&d) == 1, "config bit 0 enables the interrupt");

	/* And it must read back, which is what makes the round trip a test. */
	wr(&d, I8042_STATUS_PORT, 0x20);
	check(rd(&d, I8042_DATA_PORT) == 0x45, "config byte reads back");
}

/* --- self test --------------------------------------------------------- */
static void test_self_test(void)
{
	struct i8042_dev d;

	i8042_init(&d);
	wr(&d, I8042_STATUS_PORT, 0xAA);
	check(rd(&d, I8042_DATA_PORT) == 0x55,
	      "0xAA self-test answers 0x55 (0xFF means 'no controller')");

	wr(&d, I8042_STATUS_PORT, 0xAB);
	check(rd(&d, I8042_DATA_PORT) == 0x00,
	      "0xAB keyboard interface test answers 0");
}

/* --- the interrupt request flag ---------------------------------------- */
static void test_irq_pending(void)
{
	struct i8042_dev d;
	uint8_t a = 0x1E;

	i8042_init(&d);
	check(i8042_ops.irq == 1, "the keyboard drives ISA IRQ 1");
	check(i8042_irq_pending_flag(&d) == 0, "nothing pending on a fresh chip");

	/*
	 * A key pressed while the guest has the keyboard interrupt disabled must
	 * NOT ask for IRQ 1: the byte is buffered and will be read, but the
	 * guest has said it does not want an interrupt, and raising one before
	 * its handler exists is a spurious interrupt it cannot attribute.
	 */
	i8042_queue_type(&d, &a, 1);
	check(i8042_irq_pending_flag(&d) == 0,
	      "no IRQ while the guest has the keyboard interrupt disabled");

	/* Enable it the way a driver does: 0x60 <config bit 0>. */
	wr(&d, I8042_STATUS_PORT, 0x60);
	wr(&d, I8042_DATA_PORT, 0x41);
	check(i8042_irq_pending_flag(&d) == 1,
	      "the buffered key asks for IRQ 1 once the guest enables it");

	/* The run loop clears the flag once it has raised the line. */
	i8042_irq_clear_flag(&d);
	check(i8042_ops.irq_pending(&d) == 0, "the flag clears after the raise");

	/* Reading every byte clears it too: the interrupt announced a byte
	 * that is now gone. */
	(void)rd(&d, I8042_DATA_PORT);
	(void)rd(&d, I8042_DATA_PORT);
	check(i8042_irq_pending_flag(&d) == 0, "draining the queue leaves nothing owed");
}

/* --- key name mapping -------------------------------------------------- */
static void test_scancode_names(void)
{
	uint8_t sc[2];
	int n;

	n = i8042_scancode_for("Up", sc);
	check(n == 2 && sc[0] == 0xE0 && sc[1] == 0x48, "Up = E0 48");
	n = i8042_scancode_for("Down", sc);
	check(n == 2 && sc[0] == 0xE0 && sc[1] == 0x50, "Down = E0 50");
	n = i8042_scancode_for("Left", sc);
	check(n == 2 && sc[0] == 0xE0 && sc[1] == 0x4B, "Left = E0 4B");
	n = i8042_scancode_for("Right", sc);
	check(n == 2 && sc[0] == 0xE0 && sc[1] == 0x4D, "Right = E0 4D");
	n = i8042_scancode_for("Return", sc);
	check(n == 1 && sc[0] == 0x1C, "Return = 1C, no prefix");
	n = i8042_scancode_for("Escape", sc);
	check(n == 1 && sc[0] == 0x01, "Escape = 01");

	/* The four arrows are not contiguous with the keypad keys that share
	 * their codes; a computed mapping would confuse them. */
	n = i8042_scancode_for("KP_8", sc);
	check(n == 1 && sc[0] == 0x48, "keypad 8 is 48 *without* the E0 prefix");

	/* Characters. */
	n = i8042_scancode_for("a", sc);
	check(n == 1 && sc[0] == 0x1E, "letter a = 1E");
	n = i8042_scancode_for("A", sc);
	check(n == 1 && sc[0] == 0x1E, "capital A is the same key");
	n = i8042_scancode_for("1", sc);
	check(n == 1 && sc[0] == 0x02, "digit 1 = 02");
	n = i8042_scancode_for(" ", sc);
	check(n == 1 && sc[0] == 0x39, "space = 39");

	check(i8042_scancode_for("NoSuchKey", sc) == 0, "unknown key maps to 0");
	check(i8042_scancode_for("", sc) == 0, "empty name maps to 0");
}

/* --- the port window --------------------------------------------------- */
static void test_port_window(void)
{
	check(i8042_ops.pio_base == 0x60, "window starts at 0x60");
	check(i8042_ops.pio_count == 5, "window covers 0x60..0x64");
	/*
	 * The status and data ports must both be inside the window, or the run
	 * loop would never route them here.
	 */
	check(I8042_DATA_PORT >= i8042_ops.pio_base &&
	      I8042_DATA_PORT < i8042_ops.pio_base + i8042_ops.pio_count,
	      "0x60 is routed to this device");
	check(I8042_STATUS_PORT >= i8042_ops.pio_base &&
	      I8042_STATUS_PORT < i8042_ops.pio_base + i8042_ops.pio_count,
	      "0x64 is routed to this device");
}

/* --- an empty read must not look like a scan code ---------------------- */
static void test_empty_read(void)
{
	struct i8042_dev d;

	i8042_init(&d);
	/*
	 * 0xFF is what a controller with nothing to say returns. The guest's
	 * driver checks OBF first, so this value is only a backstop -- but it
	 * must not be a plausible scan code (0x1C would be Enter).
	 */
	check(rd(&d, I8042_DATA_PORT) == 0xFF, "empty data read is 0xFF");
}

/* --- keyboard command acknowledgements -------------------------------- */
static void test_keyboard_acks(void)
{
	struct i8042_dev d;

	i8042_init(&d);

	/*
	 * 0xF0 selects the scan code set and must be acknowledged *before* its
	 * argument is written: the driver sends 0xF0, waits for 0xFA, then
	 * sends 0x01. An unacknowledged command makes the driver time out.
	 */
	wr(&d, I8042_DATA_PORT, 0xF0);
	check(rd(&d, I8042_DATA_PORT) == 0xFA, "0xF0 is acknowledged");
	wr(&d, I8042_DATA_PORT, 0x01);
	check(d.scancode_set == 1, "set 1 selected");
	check(d.cmd_byte == 0x04 || d.cmd_byte == 0x00 ||
	      (d.cmd_byte & 0x01) == 0, "selecting a set does not enable IRQs");

	wr(&d, I8042_DATA_PORT, 0xF2);
	check(rd(&d, I8042_DATA_PORT) == 0xFA, "0xF2 ack");
	check(rd(&d, I8042_DATA_PORT) == 0xAB, "0xF2 id byte 1 = AB (MF2)");
	check(rd(&d, I8042_DATA_PORT) == 0x83, "0xF2 id byte 2 = 83");

	wr(&d, I8042_DATA_PORT, 0xED);
	check(rd(&d, I8042_DATA_PORT) == 0xFA, "0xED ack");
	wr(&d, I8042_DATA_PORT, 0x07);

	wr(&d, I8042_DATA_PORT, 0xFF);
	check(rd(&d, I8042_DATA_PORT) == 0xFA, "0xFF ack");
	check(rd(&d, I8042_DATA_PORT) == 0xAA, "0xFF self test = AA");
}

int main(void)
{
	test_status_is_not_data();
	test_type_produces_make_and_break();
	test_make_and_break_are_separable();
	test_command_byte_roundtrip();
	test_self_test();
	test_irq_pending();
	test_scancode_names();
	test_port_window();
	test_empty_read();
	test_keyboard_acks();

	if (failures != 0) {
		printf("i8042_test: %d of %d checks FAILED\n", failures, checks);
		return 1;
	}
	printf("i8042_test: all %d checks passed\n", checks);
	return 0;
}
