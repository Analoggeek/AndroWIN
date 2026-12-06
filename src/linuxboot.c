/*
 * linuxboot.c - Linux/x86 boot protocol: parse a bzImage, build the zero page.
 *
 * Nothing here touches KVM. That split is deliberate: the interesting mistakes
 * when booting Linux are (a) reading the on-disk header wrong and (b) filling
 * the zero page wrong, and both can be tested on a host with no /dev/kvm, on a
 * kernel image we have never executed. vm.c only has to decide where to put
 * the bytes and what to set in the vCPU.
 */
#include <stdio.h>
#include <string.h>

#include "linuxboot.h"

/* Compile-time proof that the structs match the documented offsets. */
#define STATIC_ASSERT(cond, name) \
	typedef char static_assert_##name[(cond) ? 1 : -1]

STATIC_ASSERT(offsetof(struct linux_boot_params, hdr) == 0x1f1, hdr_off);
STATIC_ASSERT(offsetof(struct linux_boot_params, e820_entries) == 0x1e8,
	      e820_entries_off);
STATIC_ASSERT(offsetof(struct linux_boot_params, e820_table) == 0x2d0,
	      e820_table_off);
STATIC_ASSERT(offsetof(struct linux_boot_params, sentinel) == 0x1ef,
	      sentinel_off);
STATIC_ASSERT(offsetof(struct linux_boot_params, acpi_rsdp_addr) == 0x70,
	      acpi_off);
STATIC_ASSERT(offsetof(struct linux_boot_params, ext_cmd_line_ptr) == 0xc8,
	      ext_cmdline_off);
STATIC_ASSERT(offsetof(struct linux_boot_params, edd_mbr_sig_buffer) == 0x290,
	      edd_off);
STATIC_ASSERT(offsetof(struct linux_boot_params, eddbuf) == 0xd00,
	      eddbuf_off);
STATIC_ASSERT(sizeof(struct linux_boot_params) == LINUX_BOOT_PARAMS_SIZE,
	      bootparams_size);
STATIC_ASSERT(sizeof(struct linux_screen_info) == 0x40, screen_info_size);
STATIC_ASSERT(sizeof(struct linux_setup_header) == 0x7b, setup_header_size);
STATIC_ASSERT(sizeof(struct linux_e820_entry) == LINUX_E820_ENTRY_SIZE,
	      e820_entry_size);

static void set_err(char *err, size_t err_len, const char *fmt, ...)
	__attribute__((format(printf, 3, 4)));

#include <stdarg.h>

static void set_err(char *err, size_t err_len, const char *fmt, ...)
{
	va_list ap;

	if (err == NULL || err_len == 0)
		return;
	va_start(ap, fmt);
	vsnprintf(err, err_len, fmt, ap);
	va_end(ap);
}

int linux_kernel_parse(struct linux_kernel *k, const void *file, size_t size,
		       char *err, size_t err_len)
{
	const uint8_t *b = file;
	struct linux_setup_header *h;
	uint32_t setup_sects;

	if (err != NULL && err_len > 0)
		err[0] = '\0';
	if (k == NULL || file == NULL) {
		set_err(err, err_len, "no kernel image");
		return -1;
	}
	if (size < LINUX_SETUP_HEADER_OFFSET + sizeof(struct linux_setup_header)) {
		set_err(err, err_len,
			"kernel image is %zu bytes, too small to hold a setup "
			"header", size);
		return -1;
	}

	memset(k, 0, sizeof(*k));
	k->file = file;
	k->file_size = size;

	/*
	 * The header is packed but the file buffer is not guaranteed to be
	 * aligned, so copy it out instead of casting into the buffer. Nothing
	 * below re-reads the file for protocol data.
	 */
	memcpy(&k->hdr, b + LINUX_SETUP_HEADER_OFFSET, sizeof(k->hdr));
	h = &k->hdr;

	if (h->header != LINUX_BOOT_HDR_MAGIC) {
		set_err(err, err_len,
			"not a bzImage: setup header magic is 0x%08x, expected "
			"\"HdrS\" (0x53726448)", h->header);
		return -1;
	}
	if (h->version < LINUX_BOOT_PROTO_MIN) {
		set_err(err, err_len,
			"boot protocol 2.%02x is older than 2.00",
			h->version & 0xff);
		return -1;
	}
	if ((h->loadflags & LINUX_LOAD_HIGH) == 0) {
		set_err(err, err_len,
			"not a bzImage: LOAD_HIGH is clear, so this is a "
			"zImage and needs the real-mode setup stub");
		return -1;
	}
	/*
	 * The legacy 64-bit entry point at payload + 0x200 only exists when
	 * the kernel says so. Guessing would mean jumping into the middle of
	 * startup code.
	 */
	if (h->version >= LINUX_BOOT_PROTO_XLOADF &&
	    (h->xloadflags & LINUX_XLF_KERNEL_64) == 0) {
		set_err(err, err_len,
			"kernel has no 64-bit entry point (xloadflags=0x%04x): "
			"this VMM boots 64-bit kernels only", h->xloadflags);
		return -1;
	}

	k->protocol = h->version;

	/*
	 * setup_sects == 0 means 4, a quirk kept because the field predates
	 * the convention. The "+ 1" is the boot sector: the protected-mode
	 * kernel starts one whole sector after the setup.
	 */
	setup_sects = h->setup_sects ? h->setup_sects : 4;
	k->setup_size = (setup_sects + 1) * 512u;
	if (k->setup_size > size) {
		set_err(err, err_len,
			"setup size (%u bytes) is larger than the file "
			"(%zu bytes)", k->setup_size, size);
		return -1;
	}

	/* syssize counts 16-byte paragraphs of protected-mode code. */
	k->payload_size = h->syssize * 16u;
	if (k->payload_size == 0) {
		set_err(err, err_len, "kernel payload size is zero (syssize=0)");
		return -1;
	}
	if ((size_t)k->payload_size > size - k->setup_size) {
		set_err(err, err_len,
			"kernel payload (%u bytes) does not fit in the file "
			"(%zu bytes after %u bytes of setup)",
			k->payload_size, size - k->setup_size, k->setup_size);
		return -1;
	}
	k->payload = b + k->setup_size;

	/*
	 * Load address, and this is the one field where getting it wrong is
	 * silent: the kernel decompresses to where it *thinks* it is.
	 *
	 *  - pref_address is the address the image is linked for. It wins for
	 *    every kernel that sets it, relocatable or not, because a
	 *    non-relocatable kernel must be loaded exactly there or it will
	 *    jump to an absolute address that holds something else.
	 *  - otherwise 0x100000, which is both the protocol's default and the
	 *    address a non-relocatable kernel is linked for.
	 *  - a relocatable kernel loaded somewhere it dislikes realigns itself
	 *    at init, so being off-alignment is not fatal for those.
	 *
	 * Never below 0x100000: that region holds the zero page, our page
	 * tables and the VGA hole.
	 */
	if (h->pref_address != 0 && h->pref_address <= 0xffffffffULL)
		k->load_addr = (uint32_t)h->pref_address;
	else
		k->load_addr = 0x100000u;
	if (k->load_addr < 0x100000u)
		k->load_addr = 0x100000u;
	if ((h->kernel_alignment & (h->kernel_alignment - 1u)) != 0 &&
	    h->kernel_alignment != 0) {
		set_err(err, err_len,
			"kernel_alignment 0x%x is not a power of two",
			h->kernel_alignment);
		return -1;
	}
	/*
	 * If pref_address was absent we picked 0x100000, which the kernel's own
	 * decompressor realigns to kernel_alignment -- a relocatable kernel is
	 * explicitly allowed to start misaligned and fix itself (that is what
	 * relocatable_kernel means). Only a *stated* preference has to be
	 * honoured exactly, and a stated one that is misaligned is a bug in the
	 * image, not in us.
	 */
	if (h->pref_address != 0 && h->kernel_alignment != 0 &&
	    (k->load_addr % h->kernel_alignment) != 0) {
		set_err(err, err_len,
			"pref_address 0x%llx is not aligned to the kernel's "
			"required 0x%x",
			(unsigned long long)h->pref_address,
			h->kernel_alignment);
		return -1;
	}

	/*
	 * init_size is the linear memory the kernel needs from its load address
	 * before it can read the memory map. Older headers leave it zero; the
	 * payload size is then the honest lower bound, rounded up to a page.
	 */
	k->init_size = h->init_size;
	if (k->init_size == 0)
		k->init_size = (k->payload_size + 0xfffu) & ~0xfffu;

	return 0;
}

/*
 * Append one range to the map, merging is left to the caller -- the loader's
 * ranges are subtracted before this is called, so a plain append is right.
 */
static int e820_add(struct linux_e820_entry *table, unsigned *count,
		    unsigned max, uint64_t addr, uint64_t size, uint32_t type)
{
	if (size == 0)
		return 0;               /* an empty range is not an entry */
	if (*count >= max)
		return -1;
	table[*count].addr = addr;
	table[*count].size = size;
	table[*count].type = type;
	(*count)++;
	return 0;
}

/*
 * Append [start, end) as usable RAM, minus each reserved range that falls
 * inside it.
 *
 * Subtracting is what keeps the ranges the loader occupies out of the kernel's
 * memory map. Flagging them E820_RESERVED would also work in principle, but
 * only if the kernel never reuses reserved memory -- and it does, for its own
 * early allocations. Not advertising the memory at all cannot go wrong.
 *
 * The reserved list arrives in ascending order (the caller builds it that way),
 * so this is a single walk rather than a set subtraction.
 */
static int emit_ram_minus(struct linux_e820_entry *table, unsigned *count,
			  unsigned max, uint64_t start, uint64_t end,
			  const struct linux_e820_reserve *reserved,
			  unsigned nreserved)
{
	unsigned i;

	for (i = 0; i < nreserved && start < end; i++) {
		uint64_t rs = reserved[i].addr;
		uint64_t re = reserved[i].addr + reserved[i].size;

		if (re <= start)
			continue;       /* entirely below what is left */
		if (rs >= end)
			break;          /* entirely above: nothing more to cut */
		if (rs > start) {
			if (e820_add(table, count, max, start, rs - start,
				     LINUX_E820_RAM) < 0)
				return -1;
		}
		if (re > start)
			start = re;
	}
	if (start < end)
		return e820_add(table, count, max, start, end - start,
				LINUX_E820_RAM);
	return 0;
}

int linux_build_e820(struct linux_e820_entry *table, unsigned max,
		     uint64_t ram_size,
		     const struct linux_e820_reserve *reserved,
		     unsigned nreserved)
{
	unsigned count = 0;

	if (table == NULL)
		return -1;

	/*
	 * Low memory, clamped at the top of conventional memory: the range
	 * 0x9FC00..0xA0000 is the EBDA on a real machine and 0xA0000..0x100000
	 * is the VGA/BIOS window. Both are advertised reserved so a kernel that
	 * trusts the map does not try to use them.
	 */
	{
		uint64_t low_end = ram_size < 0x9fc00u ? ram_size : 0x9fc00u;

		if (low_end > 0)
			if (e820_add(table, &count, max, 0, low_end,
				     LINUX_E820_RAM) < 0)
				return -1;
	}
	if (ram_size > 0x9fc00u) {
		uint64_t ebda_end = 0xa0000u;

		if (ebda_end > ram_size)
			ebda_end = ram_size;
		if (ebda_end > 0x9fc00u)
			if (e820_add(table, &count, max, 0x9fc00u,
				     ebda_end - 0x9fc00u,
				     LINUX_E820_RESERVED) < 0)
				return -1;
	}
	if (ram_size > 0xa0000u) {
		uint64_t hole_end = 0x100000u;

		if (hole_end > ram_size)
			hole_end = ram_size;
		if (e820_add(table, &count, max, 0xa0000u,
			     hole_end - 0xa0000u, LINUX_E820_RESERVED) < 0)
			return -1;
	}

	/*
	 * High memory, minus everything we are using down here. The zero page
	 * and the command line are below 0x100000, so only an initrd can land
	 * in this range; the loop is written generically anyway.
	 */
	if (ram_size > 0x100000u)
		if (emit_ram_minus(table, &count, max, 0x100000u, ram_size,
				   reserved, nreserved) < 0)
			return -1;

	return (int)count;
}

/*
 * Place the initrd above the kernel.
 *
 * The constraint that actually bites is `initrd_addr_max`: the kernel refuses a
 * ramdisk above it (protocol 2.03+), and the value comes from the image rather
 * than from us. A 32-bit field is used for the address, so anything above 4 GiB
 * needs ext_ramdisk_image, which only newer kernels read -- staying below 4 GiB
 * avoids depending on that.
 */
int linux_initrd_place(uint64_t load_addr, uint32_t init_size,
		       uint32_t ramdisk_size, uint64_t ram_top,
		       uint32_t *out_gpa)
{
	uint64_t start, end;

	if (out_gpa == NULL || ramdisk_size == 0)
		return -1;

	/* End of the kernel's own init region, page aligned up. */
	start = load_addr + (uint64_t)init_size;
	start = (start + LINUX_INITRD_ALIGN - 1) & ~(uint64_t)(LINUX_INITRD_ALIGN - 1);
	/* The address is stored in the 32-bit field; keep it representable. */
	if (start > 0xffffffffULL)
		return -1;
	end = start + ramdisk_size;
	if (end < start || end > ram_top)
		return -1;
	*out_gpa = (uint32_t)start;
	return 0;
}

int linux_build_boot_params(struct linux_boot_params *params,
			    const struct linux_kernel *k,
			    const char *cmdline, uint32_t cmdline_gpa,
			    const struct linux_e820_entry *e820,
			    unsigned e820_n,
			    const struct linux_e820_reserve *reserved,
			    unsigned nreserved,
			    const struct linux_initrd *initrd)
{
	struct linux_setup_header *h;

	if (params == NULL || k == NULL)
		return -1;
	if (e820_n > LINUX_E820_MAX)
		return -1;
	if (cmdline != NULL && strlen(cmdline) + 1 > LINUX_CMDLINE_MAX)
		return -1;

	h = &params->hdr;
	*h = k->hdr;                    /* start from the on-disk header */

	/*
	 * Loader identification: 0xff is "unknown boot loader", which is what
	 * a VMM honestly is. The kernel only prints it and keys a few
	 * historical quirks off known-broken IDs, none of which it will match.
	 */
	h->type_of_loader = 0xff;
	h->ext_loader_type = 0;
	h->ext_loader_ver = 0;

	/*
	 * LOAD_HIGH must stay set -- it is how the kernel knows it was loaded
	 * at 0x100000. CAN_USE_HEAP is cleared because we skipped the real-mode
	 * stub entirely: heap_end_ptr describes a heap inside that stub, which
	 * our boot path never sets up.
	 */
	h->loadflags = LINUX_LOAD_HIGH;

	/* Where the payload actually is. A relocatable kernel reads this back. */
	h->code32_start = k->load_addr;

	/* Command line: the 2.02 pointer plus the 2.06 length, so the kernel
	 * rejects an over-long line instead of overrunning its buffer. */
	h->cmd_line_ptr = cmdline_gpa;
	h->cmdline_size = LINUX_CMDLINE_MAX;
	params->ext_cmd_line_ptr = 0;

	/*
	 * The initrd. protocol 2.03+ reads ramdisk_image/ramdisk_size; the ext_
	 * pair only exists for a ramdisk above 4 GiB, which
	 * linux_initrd_place() refuses to produce, so they stay zero.
	 *
	 * A loader that leaves these zero tells the kernel "there is no
	 * ramdisk", which is a valid boot (it then tries to mount a root device
	 * and panics about the missing rootfs) -- but only if the caller really
	 * has no ramdisk. Writing a size without an address, or the reverse, is
	 * what makes the kernel decompress garbage and take a double fault.
	 */
	if (initrd != NULL && initrd->size != 0) {
		h->ramdisk_image = initrd->gpa;
		h->ramdisk_size = initrd->size;
	} else {
		h->ramdisk_image = 0;
		h->ramdisk_size = 0;
	}
	params->ext_ramdisk_image = 0;
	params->ext_ramdisk_size = 0;

	/* The memory map. */
	params->e820_entries = (uint8_t)e820_n;
	if (e820_n > 0)
		memcpy(params->e820_table, e820,
		       (size_t)e820_n * sizeof(params->e820_table[0]));

	/* Pre-E820 memory size in KiB. Only used when e820_entries == 0. */
	params->alt_mem_k = 0;

	/*
	 * Display: text geometry but no VGA hardware, so the kernel does not
	 * probe for a video device that does not exist. console=ttyS0 in the
	 * command line is what actually carries the log.
	 */
	memset(&params->screen_info, 0, sizeof(params->screen_info));
	params->screen_info.orig_video_isVGA = LINUX_VIDEO_TYPE_VGAC;
	params->screen_info.orig_video_cols = 80;
	params->screen_info.orig_video_lines = 25;
	params->screen_info.orig_video_points = 16;
	params->screen_info.flags = LINUX_VIDEO_FLAG_NOT_VGA;

	/*
	 * sentinel: Linux rewrites this and uses the low byte to detect a
	 * loader that left the kernel's own garbage in place. Zero is what a
	 * loader that has no real-mode entry point writes.
	 */
	params->sentinel = 0;

	(void)reserved;
	(void)nreserved;
	return 0;
}

int linux_cmdline_copy(void *dest, size_t dest_size, const char *cmdline)
{
	size_t n;

	if (dest == NULL || dest_size == 0)
		return -1;
	n = cmdline != NULL ? strlen(cmdline) : 0;
	if (n + 1 > dest_size)
		return -1;
	if (n > 0)
		memcpy(dest, cmdline, n);
	((char *)dest)[n] = '\0';
	return 0;
}
