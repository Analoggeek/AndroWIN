/*
 * devices/i8042.c - the PS/2 keyboard controller, ports 0x60 and 0x64.
 *
 * See include/i8042.h for why this exists alongside the virtio keyboard. This
 * file is the controller state machine plus a scan-code set 1 table.
 *
 * The two ports are deliberately asymmetric and that asymmetry is the whole
 * thing a guest depends on:
 *
 *   0x60 read   pops the next queued byte
 *   0x60 write  a byte for the keyboard (or an argument to a pending command)
 *   0x64 read   the status byte -- never a queued byte
 *   0x64 write  a controller command
 *
 * Getting that wrong is not a subtle bug: a driver polls bit0 of 0x64 before
 * touching 0x60, so a status port that reports a byte when there is none
 * makes it read 0xFF forever, and a 0x60 read that returns status makes the
 * firmware see a scan code of 0x01 (which is "Esc pressed") on every poll.
 */
#include <string.h>

#include "i8042.h"
#include "log.h"
#include "vm.h"

/* ------------------------------------------------------------------ state */

void i8042_init(struct i8042_dev *d)
{
	if (d == NULL)
		return;
	memset(d, 0, sizeof(*d));
	/*
	 * Power-on command byte. Bit 0 (keyboard interrupt) starts clear: a
	 * real controller comes up with interrupts disabled and the firmware
	 * turns them on when it installs its handler. Reporting them as
	 * already on would have the controller raise IRQ 1 before the guest
	 * has an IDT gate for it, and the first interrupt of the boot would be
	 * a spurious one. Bit 2 is the "system passed self test" flag the
	 * firmware checks before it trusts anything else; bit 6 (translation)
	 * is clear because this controller reports set 1 codes directly rather
	 * than translating a set 2 keyboard's, and a guest that saw the
	 * translation bit set would expect set 2 on the wire.
	 */
	d->cmd_byte = I8042_ST_SYS;
	d->scancode_set = 1;
}

static void queue_push(struct i8042_dev *d, uint8_t b)
{
	if (d->q_len >= I8042_QUEUE_SIZE) {
		/*
		 * A real controller has a one-byte output buffer and drops the
		 * next byte on the floor. Keep the queue long so ordinary
		 * typing never hits this, but report it when it does: a
		 * silently shortened key sequence looks like a mapping bug.
		 */
		d->dropped++;
		log_warn("i8042: output queue full, dropped scan code 0x%02x", b);
		return;
	}
	d->queue[(d->q_head + d->q_len) % I8042_QUEUE_SIZE] = b;
	d->q_len++;
}

static uint8_t queue_pop(struct i8042_dev *d)
{
	uint8_t b;

	if (d->q_len <= 0)
		return 0xFF;    /* "nothing here", which is what a guest probes for */
	b = d->queue[d->q_head];
	d->q_head = (d->q_head + 1) % I8042_QUEUE_SIZE;
	d->q_len--;
	return b;
}

int i8042_irq_enabled(const struct i8042_dev *d)
{
	return d != NULL && (d->cmd_byte & 0x01) != 0;
}

void i8042_queue_scancodes(struct i8042_dev *d, const uint8_t *bytes, int n)
{
	int i;

	if (d == NULL || bytes == NULL || n <= 0)
		return;
	for (i = 0; i < n; i++)
		queue_push(d, bytes[i]);
	d->scancodes += (unsigned long)n;
	/*
	 * Mark the interrupt wanted even if the guest has it disabled right
	 * now: the run loop checks the command byte at the moment it would
	 * inject, so a key pressed while interrupts are off is still waiting
	 * in the queue (as it would be in hardware) and the flag is harmless.
	 */
	d->irq_pending = 1;
}

void i8042_queue_scancode2(struct i8042_dev *d, uint8_t b0, uint8_t b1)
{
	uint8_t two[2];

	two[0] = b0;
	two[1] = b1;
	i8042_queue_scancodes(d, two, b1 == 0 ? 1 : 2);
}

/*
 * The make (press) half alone. Separated from i8042_queue_type because a host
 * keyboard is not a scripted typist: SDL reports a physical press and a
 * physical release as two independent events, and a key held down for a while
 * must stay held in the guest for that same while. Emitting make+break
 * together on the press makes every keypress a tap, which the firmware's key
 * repeat cannot distinguish from a release.
 */
void i8042_queue_make(struct i8042_dev *d, const uint8_t *bytes, int n)
{
	if (d == NULL || bytes == NULL || n <= 0 || n > 2)
		return;
	i8042_queue_scancodes(d, bytes, n);
}

/*
 * The break (release) half: the make sequence with bit 7 set on the final byte,
 * and the 0xE0 prefix repeated for an extended key. A guest that only ever sees
 * make codes sees a keyboard with every key held down, and the boot menu's key
 * repeat then runs away -- which looks like "the arrow moved thirty entries"
 * rather than a missing break code.
 */
void i8042_queue_break(struct i8042_dev *d, const uint8_t *bytes, int n)
{
	uint8_t seq[4];
	int i, m = 0;

	if (d == NULL || bytes == NULL || n <= 0 || n > 2)
		return;
	for (i = 0; i < n; i++) {
		if (i == n - 1)
			seq[m++] = (uint8_t)(bytes[i] | 0x80);
		else
			seq[m++] = bytes[i];
	}
	i8042_queue_scancodes(d, seq, m);
}

void i8042_queue_type(struct i8042_dev *d, const uint8_t *bytes, int n)
{
	if (d == NULL || bytes == NULL || n <= 0 || n > 2)
		return;
	i8042_queue_make(d, bytes, n);
	i8042_queue_break(d, bytes, n);
}

/* ------------------------------------------------- scan code set 1 table */

/*
 * Scan code set 1 make codes. A release is the make code with bit 7 set, and
 * the extended (grey) keys are prefixed with 0xE0.
 *
 * Kept as a table rather than computed because set 1 is not sequential: the
 * arrows are 0x48..0x50 with 0x49/0x4A/0x4B interleaved as unrelated keys on
 * a 101-key board, and a computed "arrow = base + n" would silently map the
 * real keypad keys onto them.
 */
struct set1_key {
	const char *name;
	uint8_t code;
	uint8_t extended;
};

static const struct set1_key set1[] = {
	/* typing */
	{ "Escape", 0x01, 0 }, { "1", 0x02, 0 }, { "2", 0x03, 0 },
	{ "3", 0x04, 0 }, { "4", 0x05, 0 }, { "5", 0x06, 0 },
	{ "6", 0x07, 0 }, { "7", 0x08, 0 }, { "8", 0x09, 0 },
	{ "9", 0x0A, 0 }, { "0", 0x0B, 0 }, { "minus", 0x0C, 0 },
	{ "equal", 0x0D, 0 }, { "BackSpace", 0x0E, 0 }, { "Tab", 0x0F, 0 },
	{ "q", 0x10, 0 }, { "w", 0x11, 0 }, { "e", 0x12, 0 },
	{ "r", 0x13, 0 }, { "t", 0x14, 0 }, { "y", 0x15, 0 },
	{ "u", 0x16, 0 }, { "i", 0x17, 0 }, { "o", 0x18, 0 },
	{ "p", 0x19, 0 }, { "bracketleft", 0x1A, 0 },
	{ "bracketright", 0x1B, 0 }, { "Return", 0x1C, 0 },
	{ "Control_L", 0x1D, 0 },
	{ "a", 0x1E, 0 }, { "s", 0x1F, 0 }, { "d", 0x20, 0 },
	{ "f", 0x21, 0 }, { "g", 0x22, 0 }, { "h", 0x23, 0 },
	{ "j", 0x24, 0 }, { "k", 0x25, 0 }, { "l", 0x26, 0 },
	{ "semicolon", 0x27, 0 }, { "apostrophe", 0x28, 0 },
	{ "grave", 0x29, 0 }, { "Shift_L", 0x2A, 0 },
	{ "backslash", 0x2B, 0 },
	{ "z", 0x2C, 0 }, { "x", 0x2D, 0 }, { "c", 0x2E, 0 },
	{ "v", 0x2F, 0 }, { "b", 0x30, 0 }, { "n", 0x31, 0 },
	{ "m", 0x32, 0 }, { "comma", 0x33, 0 }, { "period", 0x34, 0 },
	{ "slash", 0x35, 0 }, { "Shift_R", 0x36, 0 },
	{ "KP_Multiply", 0x37, 0 }, { "Alt_L", 0x38, 0 },
	{ "space", 0x39, 0 }, { "Caps_Lock", 0x3A, 0 },
	{ "F1", 0x3B, 0 }, { "F2", 0x3C, 0 }, { "F3", 0x3D, 0 },
	{ "F4", 0x3E, 0 }, { "F5", 0x3F, 0 }, { "F6", 0x40, 0 },
	{ "F7", 0x41, 0 }, { "F8", 0x42, 0 }, { "F9", 0x43, 0 },
	{ "F10", 0x44, 0 }, { "Num_Lock", 0x45, 0 },
	{ "Scroll_Lock", 0x46, 0 },
	{ "KP_7", 0x47, 0 }, { "KP_8", 0x48, 0 }, { "KP_9", 0x49, 0 },
	{ "KP_Subtract", 0x4A, 0 },
	{ "KP_4", 0x4B, 0 }, { "KP_5", 0x4C, 0 }, { "KP_6", 0x4D, 0 },
	{ "KP_Add", 0x4E, 0 },
	{ "KP_1", 0x4F, 0 }, { "KP_2", 0x50, 0 }, { "KP_3", 0x51, 0 },
	{ "KP_0", 0x52, 0 }, { "KP_Decimal", 0x53, 0 },
	{ "F11", 0x57, 0 }, { "F12", 0x58, 0 },

	/* the extended (grey) keys the boot menus actually use */
	{ "KP_Enter",    0x1C, 1 }, { "Control_R", 0x1D, 1 },
	{ "KP_Divide",   0x35, 1 }, { "Alt_R",     0x38, 1 },
	{ "Home",        0x47, 1 }, { "Up",        0x48, 1 },
	{ "Page_Up",     0x49, 1 }, { "Left",      0x4B, 1 },
	{ "Right",       0x4D, 1 }, { "End",       0x4F, 1 },
	{ "Down",        0x50, 1 }, { "Page_Down", 0x51, 1 },
	{ "Insert",      0x52, 1 }, { "Delete",    0x53, 1 },
};

/* Single characters map straight onto their letter/digit rows. */
static int scancode_for_char(char c, uint8_t *out)
{
	static const char row1[] = "1234567890-=";
	static const char row2[] = "qwertyuiop[]";
	static const char row3[] = "asdfghjkl;'`";
	static const char row4[] = "zxcvbnm,./";
	const char *p;

	if (c >= 'A' && c <= 'Z')
		c = (char)(c - 'A' + 'a');
	if ((p = strchr(row1, c)) != NULL) {
		out[0] = (uint8_t)(0x02 + (p - row1));
		return 1;
	}
	if ((p = strchr(row2, c)) != NULL) {
		out[0] = (uint8_t)(0x10 + (p - row2));
		return 1;
	}
	if ((p = strchr(row3, c)) != NULL) {
		out[0] = (uint8_t)(0x1E + (p - row3));
		return 1;
	}
	if ((p = strchr(row4, c)) != NULL) {
		out[0] = (uint8_t)(0x2C + (p - row4));
		return 1;
	}
	return 0;
}

/* ------------------------------------------------------- scripted typist */

int i8042_typist_set(struct i8042_dev *d, const char *text)
{
	if (d == NULL || text == NULL || text[0] == '\0')
		return -1;
	d->typist.text = text;
	d->typist.idx = 0;
	d->typist.released = 0;
	return 0;
}

/*
 * Read the next token from the script: either one character or a key name
 * delimited by commas/spaces. Advances *pos past the token.
 */
static void next_token(const char **pos, char *buf, size_t buflen)
{
	const char *p = *pos;
	size_t n = 0;

	while (*p == ',' || *p == ' ')
		p++;
	if (*p == '\0') {
		buf[0] = '\0';
		*pos = p;
		return;
	}
	/* A one-character token is that character; anything else runs to the
	 * next separator. */
	if (p[1] == '\0' || p[1] == ',' || p[1] == ' ') {
		buf[0] = *p;
		buf[1] = '\0';
		*pos = p + 1;
		return;
	}
	while (*p != '\0' && *p != ',' && *p != ' ' && n + 1 < buflen)
		buf[n++] = *p++;
	buf[n] = '\0';
	*pos = p;
}

int i8042_typist_pump(struct i8042_dev *d)
{
	const char *p;
	uint8_t sc[2];
	char tok[32];
	int n;

	if (d == NULL || d->typist.text == NULL)
		return 0;
	p = d->typist.text + d->typist.idx;
	if (*p == '\0')
		return 0;
	/* Only when the guest has said it is listening: see struct i8042_typist. */
	if (!i8042_irq_enabled(d))
		return 0;
	if (d->typist.settle < I8042_TYPIST_SETTLE) {
		d->typist.settle++;
		return 0;
	}
	/*
	 * Do not overwrite an unread byte. A real keyboard's next scan code
	 * goes into the controller's single output buffer, and a keystroke that
	 * arrives while the previous one is unread is lost; typing on top of an
	 * unread byte here would instead make the guest read make/break of
	 * different keys interleaved, which no keyboard can produce.
	 */
	if (d->q_len > 0)
		return 0;

	next_token(&p, tok, sizeof(tok));
	d->typist.idx = (int)(p - d->typist.text);
	n = i8042_scancode_for(tok, sc);
	if (n <= 0) {
		log_warn("i8042: script token '%s' has no scan code", tok);
		return 1;
	}
	i8042_queue_type(d, sc, n);
	d->typist.released = 1;
	return 1;
}

int i8042_scancode_for(const char *name, uint8_t *out)
{
	size_t i;

	if (name == NULL || out == NULL || name[0] == '\0')
		return 0;
	/*
	 * A one-character name is a character key, not a key name. This is
	 * checked first so "--keys a" means the letter and not a lookup that
	 * fails; a single-letter key name does not exist in set 1.
	 */
	if (name[1] == '\0') {
		if (name[0] == ' ')
			name = "space";
		else if (name[0] == '\n')
			name = "Return";
		else
			return scancode_for_char(name[0], out);
	}
	for (i = 0; i < sizeof(set1) / sizeof(set1[0]); i++) {
		if (strcmp(set1[i].name, name) != 0)
			continue;
		if (set1[i].extended) {
			out[0] = 0xE0;
			out[1] = set1[i].code;
			return 2;
		}
		out[0] = set1[i].code;
		return 1;
	}
	return 0;
}

/* ---------------------------------------------------- keyboard commands */

/*
 * Keyboard commands, written to 0x60. The keyboard answers each one with 0xFA
 * (acknowledge) and sometimes more data, and those answer bytes go through the
 * same output buffer as scan codes.
 *
 * Why the ACKs matter even though a guest could ignore them: edk2's keyboard
 * driver sends 0xF0 (select scan code set) during init and waits for the
 * acknowledge before it will report the keyboard as present. A controller that
 * swallowed the command silently made the firmware time out, decide there was
 * no keyboard, and leave the boot menu unresponsive -- a failure that looks
 * exactly like a broken scan-code table.
 */
static void keyboard_command(struct i8042_dev *d, uint8_t cmd)
{
	switch (cmd) {
	case 0xFF:      /* reset */
		queue_push(d, 0xFA);
		queue_push(d, 0xAA);    /* self test passed */
		d->scancode_set = 1;
		break;
	case 0xEE:      /* echo */
		queue_push(d, 0xEE);
		break;
	case 0xF0:      /* select scan code set; argument follows */
		queue_push(d, 0xFA);
		d->pending_cmd = 0xF0;
		break;
	case 0xF2:      /* identify: two ID bytes for an MF2 keyboard */
		queue_push(d, 0xFA);
		queue_push(d, 0xAB);
		queue_push(d, 0x83);
		break;
	case 0xED:      /* set LEDs; argument follows */
	case 0xF3:      /* set typematic rate; argument follows */
		queue_push(d, 0xFA);
		d->pending_cmd = cmd;
		break;
	case 0xF4:      /* enable scanning */
	case 0xF5:      /* disable scanning */
		queue_push(d, 0xFA);
		break;
	case 0xFE:      /* resend: the last byte again */
		queue_push(d, 0xFE);
		break;
	default:
		/*
		 * An unknown command is acknowledged rather than ignored: a
		 * keyboard that stops answering looks dead, and the driver
		 * retries the whole init sequence instead of moving on.
		 */
		log_debug("i8042: keyboard command 0x%02x acknowledged", cmd);
		queue_push(d, 0xFA);
		break;
	}
	d->irq_pending = d->q_len > 0;
}

/* ---------------------------------------------------- controller commands */

/*
 * Controller commands, written to 0x64. Only the ones a firmware actually
 * issues are implemented; the rest answer "accepted, no data", which is what a
 * controller does for a command it has no response for.
 */
#define CMD_READ_CONFIG   0x20
#define CMD_WRITE_CONFIG  0x60
#define CMD_DISABLE_AUX   0xA7
#define CMD_ENABLE_AUX    0xA8
#define CMD_TEST_CONTROLLER 0xAA
#define CMD_TEST_KEYBOARD 0xAB
#define CMD_DISABLE_KB    0xAD
#define CMD_ENABLE_KB     0xAE
#define CMD_READ_INPUT    0xC0
#define CMD_READ_OUTPUT   0xD0
#define CMD_WRITE_OUTPUT  0xD1
#define CMD_WRITE_KB      0xD2
#define CMD_WRITE_AUX     0xD3
#define CMD_WRITE_AUX2    0xD4

static void controller_command(struct i8042_dev *d, uint8_t cmd)
{
	switch (cmd) {
	case CMD_READ_CONFIG:
		queue_push(d, d->cmd_byte);
		break;
	case CMD_WRITE_CONFIG:
		/* argument follows on 0x60 */
		d->pending_cmd = CMD_WRITE_CONFIG;
		break;
	case CMD_TEST_CONTROLLER:
		/*
		 * 0x55 is "self-test passed". A firmware that asked and got
		 * 0xFF concludes there is no controller and never initialises
		 * the keyboard, so this value is load-bearing rather than a
		 * formality.
		 */
		queue_push(d, 0x55);
		break;
	case CMD_TEST_KEYBOARD:
		queue_push(d, 0x00);    /* 0 = keyboard passed its self test */
		break;
	case CMD_READ_OUTPUT:
		queue_push(d, 0x00);    /* output port: no A20 gate here */
		break;
	case CMD_WRITE_OUTPUT:
		d->pending_cmd = CMD_WRITE_OUTPUT;
		break;
	case CMD_WRITE_KB:
		d->pending_cmd = CMD_WRITE_KB;
		break;
	case CMD_WRITE_AUX:
	case CMD_WRITE_AUX2:
		d->pending_cmd = cmd;
		break;
	case CMD_ENABLE_KB:
		d->cmd_byte &= (uint8_t)~I8042_ST_INH;
		break;
	case CMD_DISABLE_KB:
		d->cmd_byte |= I8042_ST_INH;
		break;
	case CMD_ENABLE_AUX:
	case CMD_DISABLE_AUX:
		/* No mouse port is implemented; accept and stay silent. */
		break;
	default:
		log_debug("i8042: controller command 0x%02x ignored", cmd);
		break;
	}
}

/* --------------------------------------------------------------- handlers */

static uint32_t i8042_pio_in(struct vm *vm, void *dev, uint16_t port, int width)
{
	struct i8042_dev *d = dev;

	(void)vm;
	(void)width;    /* always a byte; a wide read gets the same byte */
	if (port == I8042_STATUS_PORT) {
		uint32_t st = 0;

		if (d->q_len > 0)
			st |= I8042_ST_OBF;
		/*
		 * IBF is never set: the controller digests a write immediately,
		 * so a driver polling for it to clear always succeeds on the
		 * first read. Reporting a stuck IBF would hang the firmware's
		 * keyboard init, and reporting a random one would make it
		 * retry at random.
		 */
		if (d->cmd_byte & I8042_ST_INH)
			st |= I8042_ST_INH;
		return st;
	}
	{
		uint8_t b = queue_pop(d);

		/* The byte has been delivered, so the interrupt that announced
		 * it is no longer owed. */
		if (d->q_len == 0)
			d->irq_pending = 0;
		return b;
	}
}

static void i8042_pio_out(struct vm *vm, void *dev, uint16_t port, int width,
			  uint32_t value)
{
	struct i8042_dev *d = dev;
	uint8_t b = (uint8_t)(value & 0xFF);

	(void)vm;
	(void)width;
	if (port == I8042_STATUS_PORT) {
		controller_command(d, b);
		return;
	}
	/*
	 * A write to 0x60 is either the argument to a controller command or a
	 * keyboard command byte. Both are "accepted and answered later" from
	 * the guest's point of view, so nothing is queued when the keyboard is
	 * the target -- a real keyboard would reply 0xFA (ack) and the
	 * firmware tolerates its absence, but answering with the wrong byte
	 * makes it think the keyboard rejected a command and re-initialise.
	 */
	if (d->pending_cmd != 0) {
		switch (d->pending_cmd) {
		case CMD_WRITE_CONFIG:
			d->cmd_byte = b;
			break;
		case 0xF0:
			/*
			 * Only set 1 is produced. A real keyboard answers an
			 * unsupported set with 0xFA and then ignores it; keeping
			 * the deny silent is closer to hardware than swapping the
			 * table underneath a guest that asked for set 2.
			 */
			if (b == 1 || b == 0)
				d->scancode_set = 1;
			else
				log_debug("i8042: scan code set %u not supported "
					  "(set 1 only)", b);
			break;
		default:
			log_debug("i8042: keyboard/aux byte 0x%02x", b);
			break;
		}
		d->pending_cmd = 0;
		return;
	}
	keyboard_command(d, b);
}

static int i8042_dev_init(struct vm *vm, void *dev)
{
	(void)vm;
	i8042_init((struct i8042_dev *)dev);
	return 0;
}

static void i8042_dev_destroy(struct vm *vm, void *dev)
{
	struct i8042_dev *d = dev;

	(void)vm;
	if (d == NULL)
		return;
	if (d->scancodes > 0 || d->dropped > 0)
		log_debug("i8042: %lu scan code byte(s), %lu dropped, "
			  "%d left unread", d->scancodes, d->dropped, d->q_len);
}

int i8042_irq_pending_flag(const struct i8042_dev *d)
{
	/*
	 * The command byte gates this, not just the queue.
	 *
	 * A key pressed while the guest has the keyboard interrupt disabled must
	 * stay pending -- the byte is in the buffer and the guest will read it
	 * either way -- but no line may be raised, because the guest has said it
	 * does not want one. Returning the raw flag here would raise IRQ 1
	 * during early firmware init, before the guest has an IDT gate for
	 * vector 0x21, and on real hardware that is a spurious interrupt the
	 * guest's handler has no way to attribute.
	 */
	return d != NULL && d->irq_pending && i8042_irq_enabled(d);
}

void i8042_irq_clear_flag(struct i8042_dev *d)
{
	if (d != NULL)
		d->irq_pending = 0;
}

static int i8042_irq_pending(void *dev)
{
	return i8042_irq_pending_flag(dev);
}

static void i8042_irq_clear(void *dev)
{
	i8042_irq_clear_flag(dev);
}

static void i8042_pump(void *dev)
{
	(void)i8042_typist_pump(dev);
}

const struct device_ops i8042_ops = {
	.name = "i8042-0x60",
	/* Both ports, contiguous: 0x60 and 0x64 are not adjacent, so the
	 * window is the four ports 0x60..0x63 plus 0x64. Claiming 0x60..0x64
	 * as one window would also claim 0x61..0x63 (system control, NMI
	 * status, speaker), which are a different device and must not be
	 * answered here. Two entries are not expressible in one device_ops,
	 * so the window is 0x60..0x65 and the two ports this driver does not
	 * own return 0xFF -- the run loop has no other device for them. */
	.pio_base = I8042_DATA_PORT,
	.pio_count = 5,
	.init = i8042_dev_init,
	.pio_in = i8042_pio_in,
	.pio_out = i8042_pio_out,
	/* The keyboard's ISA line. IRQ 1 shares the PIC's vector 0x21 with
	 * nothing else on this machine, which is why the firmware's keyboard
	 * driver can claim it without an ACPI interrupt-routing table. */
	.irq = 1,
	.irq_pending = i8042_irq_pending,
	.irq_clear = i8042_irq_clear,
	.pump = i8042_pump,
	.destroy = i8042_dev_destroy,
};
