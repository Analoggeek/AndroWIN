/*
 * tests/fwcfg_test.c - unit test for devices/fwcfg.c and its default tables.
 *
 * A guest payload can prove the device answers; it cannot easily prove the
 * *bytes* are right, and the bytes are where fw_cfg is dangerous. Every field in
 * the file directory and in the etc/e820 entries is big-endian, and a device
 * that emits little-endian still "works": the guest reads a plausible count, a
 * plausible size, and then misparses one entry later. Nothing in the guest's own
 * log points at the byte order.
 *
 * So the checks here are byte-level, against the layout OVMF parses
 * (QemuFwCfgFindFile and PlatformScanE820 in edk2), and they call the device
 * through its public entry points rather than through the port handlers -- the
 * port plumbing has its own test in the guest payload.
 */
#include <stdio.h>
#include <string.h>

#include "devices.h"
#include "fwcfg.h"

static int checks;
static int failures;

static void check(int cond, const char *what)
{
	checks++;
	if (!cond) {
		failures++;
		printf("FAIL  %s\n", what);
	}
}

static void check_eq(unsigned long got, unsigned long want, const char *what)
{
	checks++;
	if (got != want) {
		failures++;
		printf("FAIL  %s (got %lu, want %lu)\n", what, got, want);
	}
}

/* Reading an item through the public API, offset by offset, is exactly what the
 * data port does; using it here means the test covers the same code path. */
static void read_item(const struct fwcfg_dev *d, uint16_t item, uint8_t *out,
		      uint32_t len)
{
	uint32_t got = 0;

	while (got < len) {
		size_t n = fwcfg_item_read(d, item, got, out + got, len - got);

		if (n == 0)
			break;
		got += (uint32_t)n;
	}
}

static void test_signature_and_version(void)
{
	struct fwcfg_dev d;
	uint8_t buf[16];

	fwcfg_init(&d, 2u << 20, 1);
	read_item(&d, FW_CFG_SIGNATURE, buf, 4);
	/* "QEMU" on the wire, not "UMEQ": OVMF compares against this string to
	 * decide whether the device exists at all. */
	check(memcmp(buf, "QEMU", 4) == 0, "signature is QEMU in wire order");

	read_item(&d, FW_CFG_VERSION, buf, 4);
	check_eq(buf[0], 0, "version byte 0");
	check_eq(buf[1], 0, "version byte 1");
	check_eq(buf[2], 0, "version byte 2");
	check_eq(buf[3], 1, "version is 1");
	/* BIT1 is FW_CFG_F_DMA. Claiming it without a DMA interface hands the
	 * firmware a copy it cannot complete. */
	check((buf[3] & 2) == 0, "DMA feature bit is clear");
	fwcfg_destroy(&d);
}

static void test_ram_size(void)
{
	struct fwcfg_dev d;
	uint8_t buf[8];

	fwcfg_init(&d, 2u << 20, 1);	/* 2 MiB */
	read_item(&d, FW_CFG_RAM_SIZE, buf, 8);
	check_eq(buf[0], 0, "ram size byte 0");
	check_eq(buf[4], 0, "ram size byte 4");
	check_eq(buf[5], 0x20, "ram size 2 MiB, high byte of low dword");
	check_eq(buf[6], 0x00, "ram size byte 6");
	check_eq(buf[7], 0x00, "ram size byte 7");
	fwcfg_destroy(&d);

	/* A 64-bit size: the high dword must be reported, not truncated away.
	 * A firmware that only ever sees 4 GiB of address space would never
	 * notice the difference, which is why it is worth a check. */
	fwcfg_init(&d, 8ULL << 30, 1);	/* 8 GiB */
	read_item(&d, FW_CFG_RAM_SIZE, buf, 8);
	check_eq(buf[0], 0, "8 GiB: high dword byte 0");
	check_eq(buf[1], 0, "8 GiB: high dword byte 1");
	check_eq(buf[3], 2, "8 GiB: high dword byte 3");
	fwcfg_destroy(&d);
}

static void test_selector_cursor(void)
{
	struct fwcfg_dev d;
	uint8_t a, b;

	fwcfg_init(&d, 2u << 20, 1);
	/* Two consecutive reads of the signature must return 'Q' then 'E': the
	 * cursor is device state and advances, it is not a per-read offset. The
	 * first version of this device restarted at zero on every read, which
	 * turned every string comparison in the guest into "first byte equals
	 * first byte". */
	fwcfg_ops.pio_out(NULL, &d, FW_CFG_IO_SELECTOR, 2, FW_CFG_SIGNATURE);
	a = (uint8_t)fwcfg_ops.pio_in(NULL, &d, FW_CFG_IO_DATA, 1);
	b = (uint8_t)fwcfg_ops.pio_in(NULL, &d, FW_CFG_IO_DATA, 1);
	check_eq(a, 'Q', "first data read is 'Q'");
	check_eq(b, 'E', "second data read advances to 'E'");

	/* Re-selecting the same item rewinds the cursor. */
	fwcfg_ops.pio_out(NULL, &d, FW_CFG_IO_SELECTOR, 2, FW_CFG_SIGNATURE);
	a = (uint8_t)fwcfg_ops.pio_in(NULL, &d, FW_CFG_IO_DATA, 1);
	check_eq(a, 'Q', "re-selecting an item rewinds the cursor");

	/* Reading past the end returns zeroes and does not wrap to the start. */
	fwcfg_ops.pio_out(NULL, &d, FW_CFG_IO_SELECTOR, 2, FW_CFG_SIGNATURE);
	fwcfg_ops.pio_in(NULL, &d, FW_CFG_IO_DATA, 4);
	a = (uint8_t)fwcfg_ops.pio_in(NULL, &d, FW_CFG_IO_DATA, 1);
	check_eq(a, 0, "reading past the end of an item returns 0, not 'Q'");
	fwcfg_destroy(&d);
}

static void test_file_dir(void)
{
	struct fwcfg_dev d;
	uint8_t buf[512];
	uint32_t count, size;
	uint16_t select;
	char name[FW_CFG_NAME_LEN + 1];

	fwcfg_init(&d, 2u << 20, 1);
	check(fwcfg_add_file(&d, "etc/e820", "abcd", 4) > 0,
	      "add etc/e820");
	check(fwcfg_add_file(&d, "etc/reserved-memory-end", "12345678", 8) > 0,
	      "add etc/reserved-memory-end");
	check_eq(d.nfiles, 2, "two files in the directory");
	/* Duplicate names are refused: a second entry with the same name makes
	 * a firmware find whichever one it happens to parse first. */
	check(fwcfg_add_file(&d, "etc/e820", "x", 1) < 0, "duplicate refused");

	read_item(&d, FW_CFG_FILE_DIR, buf, sizeof(buf));
	/* Count, 4 bytes big-endian. */
	count = ((uint32_t)buf[0] << 24) | ((uint32_t)buf[1] << 16) |
		((uint32_t)buf[2] << 8) | buf[3];
	check_eq(count, 2, "directory count is big-endian");

	/* First entry: size(4) select(2) reserved(2) name(56). */
	size = ((uint32_t)buf[4] << 24) | ((uint32_t)buf[5] << 16) |
	       ((uint32_t)buf[6] << 8) | buf[7];
	check_eq(size, 4, "first entry size is big-endian 4");
	select = (uint16_t)((buf[8] << 8) | buf[9]);
	check_eq(select, FW_CFG_FILE_FIRST, "first entry select is 0x20");
	check_eq(buf[10], 0, "first entry reserved byte 0");
	check_eq(buf[11], 0, "first entry reserved byte 1");
	memcpy(name, buf + 12, FW_CFG_NAME_LEN);
	name[FW_CFG_NAME_LEN] = '\0';
	check(strcmp(name, "etc/e820") == 0, "first entry name is etc/e820");

	/* Second entry starts exactly 64 bytes later; an off-by-one in the entry
	 * stride is invisible until the third file. */
	size = ((uint32_t)buf[68] << 24) | ((uint32_t)buf[69] << 16) |
	       ((uint32_t)buf[70] << 8) | buf[71];
	check_eq(size, 8, "second entry size is 8");
	memcpy(name, buf + 76, FW_CFG_NAME_LEN);
	name[FW_CFG_NAME_LEN] = '\0';
	check(strcmp(name, "etc/reserved-memory-end") == 0,
	      "second entry name");
	fwcfg_destroy(&d);
}

static void test_e820_file(void)
{
	struct fwcfg_dev d;
	uint8_t buf[128];
	uint32_t len;
	unsigned i, entries;

	fwcfg_init(&d, 2u << 20, 1);
	check(fwcfg_add_default_files(&d) == 0, "default files build");

	len = fwcfg_item_size(&d, FW_CFG_FILE_FIRST);
	check_eq(len % 20, 0, "e820 file is a whole number of 20-byte entries");
	read_item(&d, FW_CFG_FILE_FIRST, buf, len);
	entries = len / 20;

	/* Entry 0: conventional low memory, 639 KiB. */
	check_eq((unsigned long)((buf[0] << 24) | (buf[1] << 16) |
				 (buf[2] << 8) | buf[3]), 0,
		 "e820[0] base high dword is 0");
	check_eq((unsigned long)((buf[8] << 24) | (buf[9] << 16) |
				 (buf[10] << 8) | buf[11]), 0,
		 "e820[0] length high dword is 0");
	check_eq((unsigned long)((buf[12] << 24) | (buf[13] << 16) |
				 (buf[14] << 8) | buf[15]), 0x0009FC00UL,
		 "e820[0] length is 639 KiB, big-endian");
	check_eq(buf[19], 1, "e820[0] type is usable memory");

	/* The 0xA0000..0x100000 hole must be reserved, not memory: a firmware
	 * that is told this is RAM puts its stack on top of the VGA window. */
	check_eq((unsigned long)((buf[20 + 8] << 24) | (buf[20 + 12] << 24) |
				 (buf[20 + 13] << 16) | (buf[20 + 14] << 8) |
				 buf[20 + 15]), 0x00060000UL,
		 "e820[1] length is the 384 KiB hole");
	check_eq(buf[20 + 19], 2, "e820[1] type is reserved");

	/* Some entry must describe RAM above 1 MiB, and the last must describe
	 * the firmware window. Both are what PEI uses to place itself. */
	check(entries >= 4, "e820 has room for low RAM, hole, high RAM, flash");
	{
		int saw_high = 0, saw_flash = 0;

		for (i = 0; i < entries; i++) {
			const uint8_t *e = buf + i * 20;
			uint64_t base = 0;
			int b;

			for (b = 0; b < 8; b++)
				base = (base << 8) | e[b];
			if (base == 0x00100000)
				saw_high = 1;
			if (base == 0xFFC00000ULL)
				saw_flash = 1;
		}
		check(saw_high, "e820 describes RAM above 1 MiB");
		check(saw_flash, "e820 describes the firmware window");
	}
	fwcfg_destroy(&d);
}

static void test_directory_matches_files(void)
{
	struct fwcfg_dev d;
	uint8_t buf[512];

	fwcfg_init(&d, 2u << 20, 1);
	fwcfg_add_default_files(&d);
	read_item(&d, FW_CFG_FILE_DIR, buf, sizeof(buf));

	/* The item number in the directory is what the firmware will select, so
	 * it has to be the number the file is actually served under. Getting
	 * these two out of step is a device that answers every lookup with an
	 * empty file. */
	check_eq(d.files[0].item, FW_CFG_FILE_FIRST,
		 "first file's item matches the directory");
	check_eq((unsigned long)(uint16_t)((buf[8] << 8) | buf[9]),
		 d.files[0].item, "directory select equals the file's item");
	check_eq(fwcfg_item_size(&d, d.files[0].item), d.files[0].size,
		 "directory size equals the file's size");
	fwcfg_destroy(&d);
}

int main(void)
{
	test_signature_and_version();
	test_ram_size();
	test_selector_cursor();
	test_file_dir();
	test_e820_file();
	test_directory_matches_files();

	printf("fwcfg: %d checks, %d failure(s)\n", checks, failures);
	return failures == 0 ? 0 : 1;
}
