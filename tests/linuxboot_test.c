/*
 * tests/linuxboot_test.c - offline checks for the Linux boot protocol layer.
 *
 * Why this exists: booting Linux is a binary outcome (a log appears, or the
 * guest sits there), and when it does not work the failure is a hang with no
 * message. Every value that goes into the handoff is therefore checked here,
 * without KVM and without a kernel: header decoding, the E820 map, the zero
 * page layout, and the load-address arithmetic.
 *
 * A synthetic bzImage is built in memory for the parsing tests, so the checks
 * run on any host with a C compiler. Real-kernel checks live in run_tests.sh
 * and are skipped when no bzImage is available.
 *
 *   cc -Iinclude -o build/tests/linuxboot_test tests/linuxboot_test.c \
 *      src/linuxboot.c
 *   ./build/tests/linuxboot_test
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "linuxboot.h"

static int failures;
static int checks;

static void ok(int cond, const char *what)
{
	checks++;
	if (!cond) {
		failures++;
		printf("FAIL  %s\n", what);
	} else {
		printf("ok    %s\n", what);
	}
}

static void ok_eq_u64(unsigned long long got, unsigned long long want,
		      const char *what)
{
	checks++;
	if (got != want) {
		failures++;
		printf("FAIL  %s (got 0x%llx, want 0x%llx)\n", what, got,
		       want);
	} else {
		printf("ok    %s\n", what);
	}
}

/* Little-endian stores: the image is a byte buffer, the header is packed. */
static void put16(unsigned char *p, unsigned v)
{
	p[0] = (unsigned char)v;
	p[1] = (unsigned char)(v >> 8);
}

static void put32(unsigned char *p, unsigned long v)
{
	p[0] = (unsigned char)v;
	p[1] = (unsigned char)(v >> 8);
	p[2] = (unsigned char)(v >> 16);
	p[3] = (unsigned char)(v >> 24);
}

/*
 * Build a minimal bzImage: 4 setup sectors by the setup_sects==0 quirk, a
 * 2 KiB payload, and a header that describes exactly that.
 */
static unsigned char *make_bzimage(size_t *len_out, int setup_sects,
				   unsigned version, unsigned loadflags,
				   unsigned xloadflags, unsigned syssize)
{
	size_t setup = ((setup_sects ? (size_t)setup_sects : 4) + 1) * 512;
	size_t total = setup + 2048;
	unsigned char *img = calloc(1, total);
	unsigned char *h = img + LINUX_SETUP_HEADER_OFFSET;

	if (img == NULL) {
		perror("calloc");
		exit(1);
	}
	*len_out = total;

	h[0] = (unsigned char)setup_sects;      /* 0x1f1 */
	put32(h + 3, syssize);                  /* 0x1f4 syssize (paras) */
	put16(h + 13, 0xAA55);                  /* 0x1fe boot_flag */
	put32(h + 17, LINUX_BOOT_HDR_MAGIC);    /* 0x202 "HdrS" */
	put16(h + 21, (unsigned)version);       /* 0x206 version */
	h[31] = 0xff;                           /* 0x210 type_of_loader */
	h[32] = (unsigned char)loadflags;       /* 0x211 loadflags */
	put32(h + 35, 0x100000);                /* 0x214 code32_start */
	put32(h + 59, 0x37ffffff);              /* 0x22c initrd_addr_max */
	put32(h + 0x3f, 0x200000);              /* 0x230 kernel_alignment */
	h[0x43] = 1;                            /* 0x234 relocatable_kernel */
	h[0x44] = 21;                           /* 0x235 min_alignment */
	put16(h + 0x45, (unsigned)xloadflags);  /* 0x236 xloadflags */
	put32(h + 0x47, 2048);                  /* 0x238 cmdline_size */
	put32(h + 0x6f, 0);                     /* 0x260 init_size (unset) */
	return img;
}

int main(void)
{
	struct linux_kernel k;
	struct linux_e820_entry e820[LINUX_E820_MAX];
	struct linux_e820_reserve res[2];
	struct linux_boot_params *params;
	unsigned char *img;
	size_t len;
	char err[256];
	int n, i;
	int have_vgac;

	printf("== setup header offsets\n");
	/* These are the numbers from boot.rst; if the struct ever moves, the
	 * static assertions in linuxboot.c catch it first, but printing them
	 * makes the expected values visible in the test output. */
	ok_eq_u64(offsetof(struct linux_boot_params, hdr), 0x1f1, "hdr at 0x1f1");
	ok_eq_u64(offsetof(struct linux_boot_params, e820_entries), 0x1e8,
		  "e820_entries at 0x1e8");
	ok_eq_u64(offsetof(struct linux_boot_params, e820_table), 0x2d0,
		  "e820_table at 0x2d0");
	ok_eq_u64(offsetof(struct linux_boot_params, eddbuf), 0xd00,
		  "eddbuf at 0xd00");
	ok_eq_u64(sizeof(struct linux_boot_params), 4096, "zero page is 4096 bytes");

	printf("== header parsing\n");
	img = make_bzimage(&len, 0, 0x020f, LINUX_LOAD_HIGH,
			   LINUX_XLF_KERNEL_64, 128);
	ok(linux_kernel_parse(&k, img, len, err, sizeof(err)) == 0,
	   "a well-formed bzImage parses");
	ok_eq_u64(k.setup_size, (4 + 1) * 512, "setup_sects 0 means 4 (+1 boot sector)");
	ok_eq_u64(k.payload_size, 128 * 16, "syssize is counted in 16-byte paras");
	ok_eq_u64(k.load_addr, 0x100000, "default load address is 0x100000");
	ok_eq_u64(k.payload - img, (4 + 1) * 512, "payload starts after the setup");
	ok_eq_u64(k.protocol, 0x020f, "protocol version is carried through");
	free(img);

	img = make_bzimage(&len, 15, 0x020c, LINUX_LOAD_HIGH,
			   LINUX_XLF_KERNEL_64, 64);
	ok(linux_kernel_parse(&k, img, len, err, sizeof(err)) == 0,
	   "explicit setup_sects parses");
	ok_eq_u64(k.setup_size, (15 + 1) * 512, "setup_sects 15 means 16 sectors");
	free(img);

	printf("== header rejection\n");
	img = make_bzimage(&len, 0, 0x020f, LINUX_LOAD_HIGH,
			   LINUX_XLF_KERNEL_64, 128);
	put32(img + LINUX_SETUP_HEADER_OFFSET + 17, 0xdeadbeef);
	ok(linux_kernel_parse(&k, img, len, err, sizeof(err)) < 0 &&
	   strstr(err, "HdrS") != NULL, "a bad magic is refused by name");
	free(img);

	img = make_bzimage(&len, 0, 0x020f, 0, LINUX_XLF_KERNEL_64, 128);
	ok(linux_kernel_parse(&k, img, len, err, sizeof(err)) < 0 &&
	   strstr(err, "zImage") != NULL, "LOAD_HIGH clear is a zImage, refused");
	free(img);

	img = make_bzimage(&len, 0, 0x020f, LINUX_LOAD_HIGH, 0, 128);
	ok(linux_kernel_parse(&k, img, len, err, sizeof(err)) < 0 &&
	   strstr(err, "64-bit") != NULL,
	   "a kernel without XLF_KERNEL_64 is refused");
	free(img);

	img = make_bzimage(&len, 0, 0x020f, LINUX_LOAD_HIGH,
			   LINUX_XLF_KERNEL_64, 0x100000);
	ok(linux_kernel_parse(&k, img, len, err, sizeof(err)) < 0 &&
	   strstr(err, "does not fit") != NULL,
	   "a payload larger than the file is refused");
	free(img);

	img = make_bzimage(&len, 0, 0x01ff, LINUX_LOAD_HIGH,
			   LINUX_XLF_KERNEL_64, 128);
	ok(linux_kernel_parse(&k, img, len, err, sizeof(err)) < 0 &&
	   strstr(err, "older") != NULL, "protocol 2.00 or older is refused");
	free(img);

	printf("== load address\n");
	img = make_bzimage(&len, 0, 0x020f, LINUX_LOAD_HIGH,
			   LINUX_XLF_KERNEL_64, 128);
	/* pref_address at 0x258, 64-bit, inside the header */
	{
		unsigned long long pref = 0x2000000ULL;
		unsigned char *h = img + LINUX_SETUP_HEADER_OFFSET;

		for (i = 0; i < 8; i++)
			h[0x67 + i] = (unsigned char)(pref >> (8 * i));
	}
	ok(linux_kernel_parse(&k, img, len, err, sizeof(err)) == 0,
	   "a kernel with pref_address parses");
	ok_eq_u64(k.load_addr, 0x2000000, "pref_address wins when it is usable");
	free(img);

	/*
	 * pref_address is not a hint for a non-relocatable kernel, it is the
	 * address the image was linked for. A kernel that cannot move and is
	 * loaded elsewhere jumps to an absolute address holding something
	 * else, so this must not depend on the relocatable flag.
	 */
	img = make_bzimage(&len, 0, 0x020f, LINUX_LOAD_HIGH,
			   LINUX_XLF_KERNEL_64, 128);
	{
		unsigned char *h = img + LINUX_SETUP_HEADER_OFFSET;
		unsigned long long pref = 0x1000000ULL;

		h[0x43] = 0;                    /* relocatable_kernel = false */
		for (i = 0; i < 8; i++)
			h[0x67 + i] = (unsigned char)(pref >> (8 * i));
	}
	ok(linux_kernel_parse(&k, img, len, err, sizeof(err)) == 0,
	   "a non-relocatable kernel with pref_address parses");
	ok_eq_u64(k.load_addr, 0x1000000,
		  "a non-relocatable kernel is loaded at its pref_address");
	free(img);

	/* Same header without pref_address: 0x100000, which is where a
	 * non-relocatable image is linked. */
	img = make_bzimage(&len, 0, 0x020f, LINUX_LOAD_HIGH,
			   LINUX_XLF_KERNEL_64, 128);
	img[LINUX_SETUP_HEADER_OFFSET + 0x43] = 0;
	ok(linux_kernel_parse(&k, img, len, err, sizeof(err)) == 0,
	   "a non-relocatable kernel without pref_address parses");
	ok_eq_u64(k.load_addr, 0x100000,
		  "a non-relocatable kernel defaults to 0x100000");
	free(img);

	printf("== initrd placement\n");
	{
		uint32_t gpa = 0;

		/* Above the kernel's init region, page aligned. */
		ok(linux_initrd_place(0x1000000, 0xbfe000, 748586, 128ULL << 20,
				      &gpa) == 0, "a 750 KiB initrd fits in 128 MiB");
		ok_eq_u64(gpa, 0x1bfe000,
			  "initrd starts at load_addr + init_size when that is aligned");

		/* Exactly on a page boundary: must not be pushed a page further. */
		ok(linux_initrd_place(0x1000000, 0x1000, 4096, 128ULL << 20,
				      &gpa) == 0, "a page-aligned initrd fits");
		ok_eq_u64(gpa, 0x1001000,
			  "an already aligned initrd is not padded again");

		/* One byte over a page: must round up, and must keep the size. */
		ok(linux_initrd_place(0x1000000, 0x1001, 4097, 128ULL << 20,
				      &gpa) == 0, "a misaligned kernel end is handled");
		ok_eq_u64(gpa, 0x1002000,
			  "a kernel end mid-page rounds the initrd up");

		/* The negative control: a ramdisk that would run past RAM. */
		ok(linux_initrd_place(0x1000000, 0xbfe000, 4096, 0x1c00000ULL,
				      &gpa) == 0,
		   "an initrd with 2 MiB of room after the kernel fits");
		ok(linux_initrd_place(0x1000000, 0xbfe000, 4096, 0x1bfe000ULL,
				      &gpa) < 0,
		   "an initrd with no room at all past the kernel is refused");
		ok(linux_initrd_place(0x1000000, 0xbfe000, 0, 128ULL << 20,
				      &gpa) < 0, "a zero-length initrd is refused");
	}

	printf("== boot_params: initrd fields\n");
	{
		struct linux_initrd rd;
		unsigned char raw[4096];

		memset(raw, 0, sizeof(raw));
		params = (struct linux_boot_params *)raw;

		memset(&rd, 0, sizeof(rd));
		rd.gpa = 0x1c00000;
		rd.size = 748586;
		img = make_bzimage(&len, 0, 0x020f, LINUX_LOAD_HIGH,
				   LINUX_XLF_KERNEL_64, 128);
		ok(linux_kernel_parse(&k, img, len, err, sizeof(err)) == 0,
		   "kernel for the initrd case parses");
		ok(linux_build_boot_params(params, &k, "console=ttyS0", 0x80000,
					   e820, 4, NULL, 0, &rd) == 0,
		   "boot_params builds with an initrd");
		ok_eq_u64(params->hdr.ramdisk_image, 0x1c00000,
			  "ramdisk_image carries the initrd address");
		ok_eq_u64(params->hdr.ramdisk_size, 748586,
			  "ramdisk_size carries the initrd length");
		ok_eq_u64(params->ext_ramdisk_image, 0,
			  "ext_ramdisk_image is zero below 4 GiB");
		free(img);

		/* And the negative control: no initrd means both fields zero, which
		 * is how the kernel is told "there is no ramdisk". */
		memset(raw, 0, sizeof(raw));
		img = make_bzimage(&len, 0, 0x020f, LINUX_LOAD_HIGH,
				   LINUX_XLF_KERNEL_64, 128);
		ok(linux_kernel_parse(&k, img, len, err, sizeof(err)) == 0,
		   "kernel for the no-initrd case parses");
		ok(linux_build_boot_params(params, &k, "console=ttyS0", 0x80000,
					   e820, 4, NULL, 0, NULL) == 0,
		   "boot_params builds without an initrd");
		ok_eq_u64(params->hdr.ramdisk_image, 0,
			  "no initrd leaves ramdisk_image zero");
		ok_eq_u64(params->hdr.ramdisk_size, 0,
			  "no initrd leaves ramdisk_size zero");
		free(img);
	}

	printf("== E820 map\n");
	n = linux_build_e820(e820, LINUX_E820_MAX, 128ULL << 20, NULL, 0);
	ok(n == 4, "128 MiB gives four entries (low RAM, EBDA, hole, high RAM)");
	ok_eq_u64(e820[0].addr, 0, "entry 0 starts at 0");
	ok_eq_u64(e820[0].size, 0x9fc00, "entry 0 is 0x9FC00 of usable low RAM");
	ok_eq_u64(e820[0].type, LINUX_E820_RAM, "entry 0 is usable");
	ok_eq_u64(e820[1].addr, 0x9fc00, "entry 1 is the EBDA");
	ok_eq_u64(e820[1].type, LINUX_E820_RESERVED, "entry 1 is reserved");
	ok_eq_u64(e820[2].addr, 0xa0000, "entry 2 is the VGA/BIOS hole");
	ok_eq_u64(e820[2].size, 0x60000, "the hole is 384 KiB");
	ok_eq_u64(e820[3].addr, 0x100000, "entry 3 is high RAM");
	ok_eq_u64(e820[3].size, (128ULL << 20) - 0x100000,
		  "high RAM runs to the top of configured memory");

	printf("== E820 reserves the loader's own ranges\n");
	/*
	 * Only ranges at or above 0x100000 are scrubbed. Low memory is left as
	 * the BIOS would: 0..0x9FC00 is advertised usable and the loader's own
	 * use of a few pages inside it is a boot-loader-local detail the kernel
	 * reads before it allocates anything. Everything the kernel might hand
	 * out later -- the initrd window especially -- has to be absent.
	 */
	res[0].addr = 0x400000;
	res[0].size = 0x100000;
	n = linux_build_e820(e820, LINUX_E820_MAX, 128ULL << 20, res, 1);
	ok(n == 5, "an E820 map with a reserved window splits high RAM");
	{
		int overlaps = 0;

		for (i = 0; i < n; i++) {
			unsigned long long s = e820[i].addr;
			unsigned long long e = s + e820[i].size;

			if (e820[i].type != LINUX_E820_RAM)
				continue;
			if (s < 0x500000 && e > 0x400000)
				overlaps++;
		}
		ok(overlaps == 0, "no usable range overlaps the initrd window");
	}
	/*
	 * And the gap before it must still be there: the previous bug emitted
	 * the piece after the reserved range but silently dropped the piece
	 * before it, which Linux would have noticed as 3 MiB of missing memory.
	 */
	ok_eq_u64(e820[3].addr, 0x100000, "RAM below the window is still listed");
	ok_eq_u64(e820[3].size, 0x300000, "and it runs up to the window");

	printf("== zero page\n");
	img = make_bzimage(&len, 0, 0x020f, LINUX_LOAD_HIGH,
			   LINUX_XLF_KERNEL_64, 128);
	ok(linux_kernel_parse(&k, img, len, err, sizeof(err)) == 0,
	   "kernel parses before building the zero page");
	n = linux_build_e820(e820, LINUX_E820_MAX, 128ULL << 20, NULL, 0);
	params = calloc(1, sizeof(*params));
	ok(params != NULL, "zero page allocated");
	ok(linux_build_boot_params(params, &k, "console=ttyS0", 0x80000,
				   e820, (unsigned)n, NULL, 0, NULL) == 0,
	   "boot_params builds");
	ok_eq_u64(params->hdr.header, LINUX_BOOT_HDR_MAGIC,
		  "the setup header signature survives");
	ok_eq_u64(params->hdr.cmd_line_ptr, 0x80000, "cmd_line_ptr is set");
	ok_eq_u64(params->hdr.cmdline_size, LINUX_CMDLINE_MAX,
		  "cmdline_size is set");
	ok_eq_u64(params->hdr.type_of_loader, 0xff,
		  "type_of_loader says 'unknown loader'");
	ok_eq_u64(params->hdr.loadflags, LINUX_LOAD_HIGH,
		  "LOAD_HIGH is preserved, CAN_USE_HEAP cleared");
	ok_eq_u64(params->hdr.code32_start, 0x100000,
		  "code32_start matches the load address");
	ok_eq_u64(params->e820_entries, (unsigned)n, "e820_entries is the count");
	ok_eq_u64(params->e820_table[0].addr, e820[0].addr,
		  "the E820 table is copied into the zero page");
	ok_eq_u64(params->hdr.ramdisk_image, 0, "no initrd: ramdisk_image is 0");
	ok_eq_u64(params->hdr.ramdisk_size, 0, "no initrd: ramdisk_size is 0");
	have_vgac = params->screen_info.orig_video_isVGA ==
		    LINUX_VIDEO_TYPE_VGAC &&
		    (params->screen_info.flags & LINUX_VIDEO_FLAG_NOT_VGA);
	ok(have_vgac, "screen_info says text mode, not VGA");
	free(params);
	free(img);

	printf("== command line copy\n");
	{
		char line[64];

		ok(linux_cmdline_copy(line, sizeof(line), "console=ttyS0") == 0,
		   "a short command line copies");
		ok(strcmp(line, "console=ttyS0") == 0,
		   "and arrives NUL terminated");
		ok(linux_cmdline_copy(line, 4, "console=ttyS0") < 0,
		   "an over-long command line is refused");
	}

	printf("\n%d checks, %d failed\n", checks, failures);
	return failures == 0 ? 0 : 1;
}
