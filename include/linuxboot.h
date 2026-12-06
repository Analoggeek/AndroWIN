#ifndef VMMON_LINUXBOOT_H
#define VMMON_LINUXBOOT_H

/*
 * linuxboot.h - boot a real x86 Linux kernel with the Linux boot protocol.
 *
 * Why this is a header of plain structs rather than "include the kernel's own
 * <asm/bootparam.h>": the VMM ships as one binary and must build without a
 * kernel tree. The layouts below are the protocol, not a kernel release -- the
 * boot protocol has been backwards compatible since 2.02, and
 * Documentation/arch/x86/boot.rst prints the field offsets we depend on. The
 * static assertions in linuxboot.c are what make a typo a compile error.
 *
 * The protocol in one paragraph: a bzImage is a real-mode `setup` stub followed
 * by the compressed protected-mode kernel. The stub's header ("setup header",
 * file offset 0x1f1) describes where everything goes. We never run the stub.
 * Since protocol 2.12 a 64-bit loader may load the protected-mode payload
 * itself, build `struct boot_params` (the "zero page") by hand, and enter the
 * kernel at (load address + 0x200) in long mode with %rsi pointing at
 * boot_params. That is the whole interface, and it is what this file models.
 */

#include <stddef.h>
#include <stdint.h>

/* Header magic and the flags that decide how we may load the kernel. */
#define LINUX_BOOT_HDR_MAGIC   0x53726448u  /* "HdrS", little endian        */
#define LINUX_BOOT_PROTO_MIN   0x0200u      /* oldest protocol we understand */
#define LINUX_BOOT_PROTO_XLOADF 0x020cu     /* 2.12 introduced xloadflags    */

/* loadflags (offset 0x211) */
#define LINUX_LOAD_HIGH        0x01u  /* kernel at 0x100000, not 0x10000 */

/* xloadflags (offset 0x236) */
#define LINUX_XLF_KERNEL_64            0x0001u
#define LINUX_XLF_CAN_BE_LOAD_ABOVE_4G 0x0002u

#define LINUX_BOOT_PARAMS_SIZE 4096u
#define LINUX_E820_MAX         128u   /* sizeof(e820_table) / 20           */
#define LINUX_E820_ENTRY_SIZE  20u
#define LINUX_E820_RAM         1u
#define LINUX_E820_RESERVED    2u

/* Command line placement: anywhere below 0xA0000; this is where the real-mode
 * stub would have kept its heap, and our own boot images stay below 0x100000
 * too, so nothing else in this project writes there. */
#define LINUX_CMDLINE_GPA      0x00080000u
#define LINUX_CMDLINE_MAX      4096u

/*
 * Initrd placement.
 *
 * The protocol says the ramdisk may live anywhere in low memory below
 * hdr.initrd_addr_max, and that it must be page aligned because the kernel
 * maps it a page at a time. Putting it *above* the kernel instead is the
 * arrangement every real bootloader uses, and it is the only one that works
 * once the ramdisk is bigger than the 640 KiB hole: the range
 * [0x100000, load_addr) is free, but a 750 KiB initramfs does not fit there
 * together with the kernel.
 *
 * So: place it just past the end of the kernel's init_size, aligned up to a
 * page. That keeps it out of the kernel's own decompression region (which the
 * kernel may reuse once it has unpacked itself) and out of the way of
 * everything else the loader owns.
 */
#define LINUX_INITRD_ALIGN     4096u

/*
 * setup_header - the on-disk header at bzImage offset 0x1f1.
 *
 * Exactly the fields we read or write, in protocol order. The comments carry
 * the documented offset because that is the part that has to be right; the
 * struct is packed so the compiler cannot disagree with the table.
 */
struct linux_setup_header {
	uint8_t  setup_sects;           /* 0x1f1: 0 means 4 */
	uint16_t root_flags;            /* 0x1f2 */
	uint32_t syssize;               /* 0x1f4: protected-mode size in 16-byte paras */
	uint16_t ram_size;              /* 0x1f8 */
	uint16_t vid_mode;              /* 0x1fa */
	uint16_t root_dev;              /* 0x1fc */
	uint16_t boot_flag;             /* 0x1fe: 0xAA55 */
	uint16_t jump;                  /* 0x200 */
	uint32_t header;                /* 0x202: "HdrS" */
	uint16_t version;               /* 0x206 */
	uint32_t realmode_swtch;        /* 0x208 */
	uint16_t start_sys_seg;         /* 0x20c */
	uint16_t kernel_version;        /* 0x20e */
	uint8_t  type_of_loader;        /* 0x210 */
	uint8_t  loadflags;             /* 0x211 */
	uint16_t setup_move_size;       /* 0x212 */
	uint32_t code32_start;          /* 0x214 */
	uint32_t ramdisk_image;         /* 0x218: boot loader writes */
	uint32_t ramdisk_size;          /* 0x21c: boot loader writes */
	uint32_t bootsect_kludge;       /* 0x220 */
	uint16_t heap_end_ptr;          /* 0x224 */
	uint8_t  ext_loader_ver;        /* 0x226 */
	uint8_t  ext_loader_type;       /* 0x227 */
	uint32_t cmd_line_ptr;          /* 0x228: boot loader writes */
	uint32_t initrd_addr_max;       /* 0x22c */
	uint32_t kernel_alignment;      /* 0x230 */
	uint8_t  relocatable_kernel;    /* 0x234 */
	uint8_t  min_alignment;         /* 0x235 */
	uint16_t xloadflags;            /* 0x236 */
	uint32_t cmdline_size;          /* 0x238 */
	uint32_t hardware_subarch;      /* 0x23c */
	uint64_t hardware_subarch_data; /* 0x240 */
	uint32_t payload_offset;        /* 0x248 */
	uint32_t payload_length;        /* 0x24c */
	uint64_t setup_data;            /* 0x250 */
	uint64_t pref_address;          /* 0x258 */
	uint32_t init_size;             /* 0x260 */
	uint32_t handover_offset;       /* 0x264 */
	uint32_t kernel_info_offset;    /* 0x268 */
} __attribute__((packed));

#define LINUX_SETUP_HEADER_OFFSET 0x1f1u

/*
 * screen_info - the first 0x40 bytes of the zero page.
 *
 * This is how a loader tells the kernel what kind of display exists. With no
 * VGA hardware the honest answer is "text mode geometry, but not VGA":
 * VIDEO_TYPE_VGAC with VIDEO_FLAG_NOT_VGA. The kernel then never probes VGA,
 * and console=ttyS0 is what actually receives the log.
 */
struct linux_screen_info {
	uint8_t  orig_x;             /* 0x00 */
	uint8_t  orig_y;             /* 0x01 */
	uint16_t ext_mem_k;          /* 0x02 */
	uint16_t orig_video_page;    /* 0x04 */
	uint8_t  orig_video_mode;    /* 0x06 */
	uint8_t  orig_video_cols;    /* 0x07 */
	uint8_t  flags;              /* 0x08 */
	uint8_t  unused2;            /* 0x09 */
	uint16_t orig_video_ega_bx;  /* 0x0a */
	uint16_t unused3;            /* 0x0c */
	uint8_t  orig_video_lines;   /* 0x0e */
	uint8_t  orig_video_isVGA;   /* 0x0f */
	uint16_t orig_video_points;  /* 0x10 */
	uint16_t lfb_width;          /* 0x12 */
	uint16_t lfb_height;         /* 0x14 */
	uint16_t lfb_depth;          /* 0x16 */
	uint32_t lfb_base;           /* 0x18 */
	uint32_t lfb_size;           /* 0x1c */
	uint16_t cl_magic;           /* 0x20 */
	uint16_t cl_offset;          /* 0x22 */
	uint16_t lfb_linelength;     /* 0x24 */
	uint8_t  red_size;           /* 0x26 */
	uint8_t  red_pos;            /* 0x27 */
	uint8_t  green_size;         /* 0x28 */
	uint8_t  green_pos;          /* 0x29 */
	uint8_t  blue_size;          /* 0x2a */
	uint8_t  blue_pos;           /* 0x2b */
	uint8_t  rsvd_size;          /* 0x2c */
	uint8_t  rsvd_pos;           /* 0x2d */
	uint16_t vesapm_seg;         /* 0x2e */
	uint16_t vesapm_off;         /* 0x30 */
	uint16_t pages;              /* 0x32 */
	uint16_t vesa_attributes;    /* 0x34 */
	uint32_t capabilities;       /* 0x36 */
	uint32_t ext_lfb_base;       /* 0x3a */
	uint8_t  _reserved[2];       /* 0x3e */
} __attribute__((packed));

#define LINUX_VIDEO_TYPE_VGAC   0x22
#define LINUX_VIDEO_FLAG_NOT_VGA 0x04u

/* One E820 entry as the kernel expects it: 8 + 8 + 4 bytes, packed. */
struct linux_e820_entry {
	uint64_t addr;
	uint64_t size;
	uint32_t type;
} __attribute__((packed));

/* A range the loader is using and must not advertise as free RAM. */
struct linux_e820_reserve {
	uint64_t addr;
	uint64_t size;
};

/*
 * boot_params - the zero page.
 *
 * Only the fields a boot loader is responsible for are spelled out by name;
 * everything else is padding of the documented size, which is what keeps the
 * named fields at their documented offsets. The array is the full 4096 bytes,
 * so writing through this struct and handing its address to the kernel is the
 * entire contract.
 */
struct linux_boot_params {
	struct linux_screen_info screen_info;   /* 0x000/0x40 */
	uint8_t  apm_bios_info[0x14];           /* 0x040 */
	uint8_t  _pad1[4];                      /* 0x054 */
	uint64_t tboot_addr;                    /* 0x058 */
	uint8_t  ist_info[0x10];                /* 0x060 */
	uint64_t acpi_rsdp_addr;                /* 0x070 */
	uint8_t  _pad2[8];                      /* 0x078 */
	uint8_t  hd0_info[16];                  /* 0x080 */
	uint8_t  hd1_info[16];                  /* 0x090 */
	uint8_t  sys_desc_table[0x10];          /* 0x0a0 */
	uint8_t  olpc_ofw_header[0x10];         /* 0x0b0 */
	uint32_t ext_ramdisk_image;             /* 0x0c0 */
	uint32_t ext_ramdisk_size;              /* 0x0c4 */
	uint32_t ext_cmd_line_ptr;              /* 0x0c8 */
	uint8_t  _pad3[0x70];                   /* 0x0cc */
	uint32_t cc_blob_address;               /* 0x13c */
	uint8_t  edid_info[0x80];               /* 0x140 */
	uint8_t  efi_info[0x20];                /* 0x1c0 */
	uint32_t alt_mem_k;                     /* 0x1e0 */
	uint32_t scratch;                       /* 0x1e4 */
	uint8_t  e820_entries;                  /* 0x1e8 */
	uint8_t  eddbuf_entries;                /* 0x1e9 */
	uint8_t  edd_mbr_sig_buf_entries;       /* 0x1ea */
	uint8_t  kbd_status;                    /* 0x1eb */
	uint8_t  secure_boot;                   /* 0x1ec */
	uint8_t  _pad4[2];                      /* 0x1ed */
	uint8_t  sentinel;                      /* 0x1ef */
	uint8_t  _pad5[1];                      /* 0x1f0 */
	struct linux_setup_header hdr;          /* 0x1f1/0x78 */
	uint8_t  _pad6[0x24];                   /* 0x26c..0x28f */
	uint8_t  edd_mbr_sig_buffer[0x40];      /* 0x290 */
	struct linux_e820_entry e820_table[LINUX_E820_MAX]; /* 0x2d0 */
	uint8_t  _pad6b[0x30];                  /* 0xcd0..0xcff */
	uint8_t  eddbuf[0x1ec];                 /* 0xd00 */
	uint8_t  _pad7[0x114];                  /* 0xeec..0xfff */
} __attribute__((packed));

#define LINUX_BOOTPARAMS_E820_ENTRIES_OFF 0x1e8u
#define LINUX_BOOTPARAMS_E820_TABLE_OFF   0x2d0u
#define LINUX_BOOTPARAMS_HDR_OFF          0x1f1u

/* What we decoded from a bzImage. `payload` points into the caller's buffer. */
struct linux_kernel {
	const void *file;            /* whole bzImage */
	size_t      file_size;

	struct linux_setup_header hdr;

	uint32_t setup_size;         /* (setup_sects ?: 4) + 1 sectors */
	uint32_t payload_size;       /* protected-mode part, from syssize */
	const uint8_t *payload;      /* file + setup_size */

	uint32_t load_addr;          /* where the payload must be copied */
	uint32_t init_size;          /* linear RAM the kernel needs to start */
	uint16_t protocol;           /* hdr.version, for the log */
};

/*
 * Parse and sanity check a bzImage.
 *
 * Rejects: no "HdrS" magic, protocol older than 2.00, LOAD_HIGH clear (a
 * zImage, which needs the real-mode stub we do not run), xloadflags without
 * XLF_KERNEL_64 (no legacy 64-bit entry point), and a payload that runs past
 * the end of the file. Returns 0 on success, -1 with `err` filled on failure.
 */
int linux_kernel_parse(struct linux_kernel *k, const void *file, size_t size,
		       char *err, size_t err_len);

/*
 * Build the E820 map the kernel will see.
 *
 * `ram_size` is the RAM KVM actually has; `reserved` are the ranges the loader
 * is using (zero page, command line, initrd) and they are subtracted from the
 * usable ranges, not merely flagged -- Linux may allocate from any range it is
 * told is RAM.
 *
 * Returns the number of entries, or -1 if the table is too small.
 */
int linux_build_e820(struct linux_e820_entry *table, unsigned max,
		     uint64_t ram_size,
		     const struct linux_e820_reserve *reserved,
		     unsigned nreserved);

/*
 * Where to put the initrd, and how to describe it.
 *
 * linux_initrd_place() is separate from the zero page on purpose: the address
 * has to be known *before* the E820 map is built (the ramdisk is one of the
 * ranges the map must not call usable), while the fields that describe it are
 * written into boot_params afterwards.
 *
 * initrd->size is the size in bytes of the compressed image; init->data is
 * only read by the caller that copies it into guest RAM.
 */
struct linux_initrd {
	uint32_t gpa;          /* where it will live, page aligned   */
	uint32_t size;         /* bytes                              */
	const void *data;      /* host pointer, not used here        */
};

/*
 * Fill the zero page. `params` must already be zeroed by the caller (which is
 * also how it arrives from the bzImage: the setup header is copied in here).
 *
 * Returns 0 on success, -1 on failure.
 */
int linux_build_boot_params(struct linux_boot_params *params,
			    const struct linux_kernel *k,
			    const char *cmdline, uint32_t cmdline_gpa,
			    const struct linux_e820_entry *e820,
			    unsigned e820_n,
			    const struct linux_e820_reserve *reserved,
			    unsigned nreserved,
			    const struct linux_initrd *initrd);

/*
 * Pick the address for an initrd of `size` bytes given the kernel's
 * load address and init_size. Returns 0 and fills `out_gpa`, or -1 if the
 * ramdisk would not fit below `ram_top` (the end of RAM).
 */
int linux_initrd_place(uint64_t load_addr, uint32_t init_size,
		       uint32_t ramdisk_size, uint64_t ram_top,
		       uint32_t *out_gpa);

/* Copy `cmdline` and its NUL into `dest`, which must hold `dest_size` bytes. */
int linux_cmdline_copy(void *dest, size_t dest_size, const char *cmdline);

/* The recommended command line for a serial-only machine. */
#define LINUX_DEFAULT_CMDLINE \
	"console=ttyS0,115200 earlyprintk=serial,ttyS0,115200 " \
	"panic=-1 ignore_loglevel"

#endif /* VMMON_LINUXBOOT_H */
