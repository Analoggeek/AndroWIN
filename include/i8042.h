#ifndef VMMON_I8042_H
#define VMMON_I8042_H

/*
 * i8042.h - the PS/2 keyboard controller.
 *
 * An XT/AT keyboard is reached through a *controller*, not directly: the
 * keyboard itself speaks a serial protocol over two clock/data lines, and the
 * i8042 is the chip that turns that into two I/O ports. Guests never see the
 * serial side. What they see is:
 *
 *   0x60  data     - read the next byte the controller has for us (scan
 *                    codes, or a controller response); write a byte to the
 *                    keyboard (a command, or an argument to one)
 *   0x64  status   - read:  the status byte. bit0 = output buffer full (there
 *                    is a byte at 0x60 to read), bit1 = input buffer full (the
 *                    controller is still digesting our last write)
 *                    write: a controller command (0x20 read config byte, 0x64
 *                    write config byte, 0xAA self-test, 0xD1 write output
 *                    port, ...)
 *
 * Why this exists at all when there is a virtio keyboard: UEFI's *boot manager*
 * and its setup browser read the keyboard through this chip. The virtio input
 * device is a PCI function, and a device driver for it only exists once DXE
 * has loaded one -- so before the boot menu draws, the only keyboard a PC
 * firmware can see is the PS/2 one. That is the difference between "the guest
 * has a keyboard driver" and "the firmware's own menus work".
 *
 * Scan code set 1 (made/unmade pairs, 0xE0-prefixed extended codes) is what the
 * controller reports, because that is what the firmware's ConSplitter expects
 * from a legacy controller.
 */
#include <stdint.h>

#include "devices.h"

#define I8042_DATA_PORT   0x60
#define I8042_STATUS_PORT 0x64

/* Status register bits, as the guest reads them at 0x64. */
#define I8042_ST_OBF  0x01   /* output buffer full: a byte is waiting at 0x60 */
#define I8042_ST_IBF  0x02   /* input buffer full: controller is still busy   */
#define I8042_ST_SYS  0x04   /* self-test passed (set after 0xAA)             */
#define I8042_ST_A2   0x08   /* last write went to 0x64, not 0x60             */
#define I8042_ST_INH  0x10   /* keyboard inhibit (from the command byte)       */
#define I8042_ST_AUX  0x20   /* byte came from the aux (mouse) port           */
#define I8042_ST_TOUT 0x40   /* transmit timeout                              */
#define I8042_ST_PERR 0x80   /* parity error                                  */

/*
 * The queue has to hold a whole key release plus anything the command parser
 * answers with, because a guest may not read 0x60 for thousands of
 * instructions while it is busy elsewhere. 64 bytes is several keypresses;
 * overflow drops the newest byte and counts it, which is exactly what a real
 * controller's one-byte buffer does from the guest's point of view.
 */
#define I8042_QUEUE_SIZE 64

/*
 * A scripted typist: the stand-in for a person at the keyboard when there is no
 * window (the test harness, and every headless run).
 *
 * Why it is a state machine rather than a queue filled at startup: a key that is
 * already in the controller's buffer when the guest begins booting is *typeahead*,
 * not a keypress. Firmware sees it before its own self-test answers and reads it
 * as one of them -- the guest asks "did the controller pass 0xAA?" and gets the
 * letter instead of 0x55. So the text is held here and released only once the
 * guest has enabled the keyboard interrupt, which is the guest saying "I have a
 * handler and I am listening now". That is also when a real person would start
 * typing.
 */
struct i8042_typist {
	const char *text;
	int idx;
	int released;   /* 1 once the guest enabled the keyboard interrupt */
	/*
	 * Settle count, in run-loop iterations, since the guest enabled the
	 * interrupt. A guest enables it *during* its own controller
	 * initialisation -- right after it writes the configuration byte and
	 * before it reads that byte back to confirm it. Typing at that instant
	 * puts a scan code in front of the confirmation value, and the guest
	 * reads the key as its own config byte. A person at a keyboard does not
	 * type during the first millisecond after BIOS init either; this is the
	 * model of that, not a timer.
	 */
	int settle;
};

/* Run-loop iterations the typist waits after the guest enables the keyboard
 * interrupt. Enough to be past the guest's own initialisation reads, short
 * enough not to matter against a boot. */
#define I8042_TYPIST_SETTLE 500

struct i8042_dev {
	/* Bytes waiting to be read at 0x60, oldest at `q_head`. */
	uint8_t queue[I8042_QUEUE_SIZE];
	int q_head;
	int q_len;
	unsigned long dropped;      /* bytes lost to a full queue            */

	/*
	 * The command byte. The firmware reads it with controller command 0x20
	 * and writes it back with 0x60, so it has to round-trip: a guest that
	 * turns the keyboard's interrupt on needs to see that bit come back.
	 */
	uint8_t cmd_byte;

	/* Set when the last write to 0x64 named a command that takes an
	 * argument, so the next write to 0x60 is that argument rather than a
	 * keyboard byte. */
	uint8_t pending_cmd;

	/* Which port the next 0x60 write targets: 0 = keyboard, 1 = aux. */
	int write_aux;

	/*
	 * Which scan code set the guest selected (0xF0). Only set 1 is
	 * produced; the value is tracked so 0xF0 with an unsupported set can
	 * be answered the way a real keyboard does -- by not acknowledging --
	 * instead of silently pretending set 2 means set 1.
	 */
	int scancode_set;

	/* Set by the device when it wants IRQ 1 raised; cleared once the run
	 * loop has raised it. The device never touches KVM itself. */
	int irq_pending;

	unsigned long scancodes;    /* scan codes queued, for the end-of-run log */

	/* See struct i8042_typist. An empty script means "nobody is typing". */
	struct i8042_typist typist;
};

void i8042_init(struct i8042_dev *d);

/*
 * Queue one scan code sequence and ask for IRQ 1.
 *
 * `bytes` is a little array of set-1 bytes: 0x48 for "down arrow pressed",
 * 0xC8 for released, 0xE0 0x48 for the extended (grey) down arrow. Both the
 * E0-prefixed and the plain form are accepted because the firmware's keyboard
 * driver distinguishes them and a test that only ever sends one form does not
 * exercise the parser.
 */
void i8042_queue_scancodes(struct i8042_dev *d, const uint8_t *bytes, int n);

/* Queue a single make/break byte. Convenience for the two-byte cases. */
void i8042_queue_scancode2(struct i8042_dev *d, uint8_t b0, uint8_t b1);

/*
 * Queue a complete keystroke: the make sequence followed by its break
 * sequence. `bytes` is the make form (one byte, or 0xE0 + code); the break form
 * is the same with bit 7 set on the final byte and the 0xE0 prefix repeated for
 * an extended key.
 *
 * A guest that only ever sees make codes sees a keyboard with every key held
 * down. The boot menu's key repeat then runs away, which looks like "the arrow
 * key moved thirty entries" rather than a missing break code.
 *
 * This is the scripted typist's primitive: one call is one tap. Host input does
 * NOT use it -- SDL reports the press and the release as separate events, so
 * it uses i8042_queue_make on keydown and i8042_queue_break on keyup.
 */
void i8042_queue_type(struct i8042_dev *d, const uint8_t *bytes, int n);

/* The make (press) half alone: the bytes as given. */
void i8042_queue_make(struct i8042_dev *d, const uint8_t *bytes, int n);

/*
 * The break (release) half alone: bit 7 set on the final byte, the 0xE0 prefix
 * repeated for an extended key.
 */
void i8042_queue_break(struct i8042_dev *d, const uint8_t *bytes, int n);

/*
 * Arm the scripted typist. Characters are typed one per call to
 * i8042_typist_pump(), once the guest has enabled the keyboard interrupt.
 * Returns 0, or -1 for an empty script.
 *
 * The script is a sequence of tokens separated by commas or spaces, so a boot
 * menu can be driven rather than only typed at:
 *
 *     "Down,Down,Return"        three presses of the down arrow, then Enter
 *     "hello"                   typed as five characters
 *
 * A token longer than one character is looked up in the key-name table (Up,
 * Down, Left, Right, Return, Escape, F1..F12, ...); a single character is that
 * character. Without this there is no way to reach a boot menu entry from the
 * command line, because the arrows have no printable character.
 */
int i8042_typist_set(struct i8042_dev *d, const char *text);

/*
 * Release the next character if the guest is listening and the buffer is empty.
 * Returns 1 if a key was typed, 0 if not.
 */
int i8042_typist_pump(struct i8042_dev *d);

/* Translate a host keysym-ish name ("Up", "Return", 'a') to set-1 make bytes.
 * Returns the number of bytes written to `out`, 0 if the key is not mapped. */
int i8042_scancode_for(const char *name, uint8_t *out);

/* 1 if the guest has enabled the keyboard interrupt in the command byte. */
int i8042_irq_enabled(const struct i8042_dev *d);

/*
 * 1 while the device is holding an interrupt for the guest.
 *
 * The run loop owns the raising (see struct device_ops.irq); these two are the
 * device's half of that contract and are exposed so a test can check the flag
 * without reaching into the struct.
 */
int  i8042_irq_pending_flag(const struct i8042_dev *d);

/* Clear the flag once the line has been raised. */
void i8042_irq_clear_flag(struct i8042_dev *d);

extern const struct device_ops i8042_ops;

#endif /* VMMON_I8042_H */
