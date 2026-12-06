#ifndef VMMON_FWCFG_H
#define VMMON_FWCFG_H

#include <stddef.h>
#include <stdint.h>

/*
 * fwcfg.h - the QEMU firmware configuration device (fw_cfg).
 *
 * Why firmware needs this at all: on a PC a firmware discovers RAM by walking
 * the e820 map the BIOS left in RAM. There is no BIOS here. UEFI's SEC phase
 * runs with no memory map and no interrupts, and it is fw_cfg -- not RAM, not a
 * table, not a device probe -- that tells it how much memory exists and where
 * its own flash landed. An OVMF boot with no fw_cfg does not fail loudly: it
 * probes RAM by writing and reading back, believes whatever survives, and
 * builds a memory map that is wrong in a way that shows up much later as a hang.
 *
 * The interface is two I/O ports:
 *
 *   0x510  selector, write-only, 16 bits. Writes the item number.
 *   0x511  data, read-only, one byte per access. Each read returns the next
 *          byte of the selected item and advances the cursor.
 *
 * There is a DMA interface at 0x514 too. It is deliberately absent: OVMF probes
 * for it by reading the version item's flag word, and a guest that believes DMA
 * works will hand control of the copy to a device that does not implement it.
 * Version 1 with no feature bits is a complete, honest answer.
 *
 * Byte order on the wire is BIG-endian, including the lengths inside the file
 * directory and the fields of the etc/e820 entries -- fw_cfg is an IBM PC
 * device wearing a little-endian hat, and OVMF's library byte-swaps what it
 * reads. Getting this wrong does not produce an error: it produces a file of
 * length 0x00040000 instead of 0x00000400 and a firmware that reads garbage.
 *
 * Every fw_cfg device must answer the signature item. OVMF's first act with the
 * device is to read item 0x0000 and compare it against "QEMU"; a device that
 * answers anything else (or nothing) is treated as absent for the rest of the
 * boot, so a mistake here is silent and total.
 */

#define FW_CFG_IO_SELECTOR 0x510
#define FW_CFG_IO_DATA     0x511

/* Numeric items OVMF actually reads. */
#define FW_CFG_SIGNATURE   0x0000
#define FW_CFG_VERSION     0x0001
#define FW_CFG_SYSTEM_UUID 0x0002
#define FW_CFG_RAM_SIZE    0x0003
#define FW_CFG_NB_CPUS     0x0005
#define FW_CFG_FILE_DIR    0x0019

/* First item number handed to files in the directory. 0x20 upward is the
 * convention QEMU uses; anything >= 0x20 works, and using the conventional base
 * keeps the log readable and lets a future item be added without moving files. */
#define FW_CFG_FILE_FIRST  0x0020

#define FW_CFG_MAX_FILES   8
#define FW_CFG_NAME_LEN    56

/* Interface version. Bit 0 of the low byte is the DMA flag in QEMU's numbering;
 * zero here means "no DMA", which is the point. */
#define FW_CFG_VERSION_NO_DMA 1

struct fwcfg_file {
	/* Name as OVMF looks it up -- "etc/e820", not a path. */
	char name[FW_CFG_NAME_LEN];
	uint16_t item;
	uint8_t *data;
	uint32_t size;
	/* Owned storage, if any. Static blobs (the signature, the e820 table)
	 * point straight at a const buffer and are never freed. */
	int owns_data;
};

struct fwcfg_dev {
	uint16_t selector;
	uint32_t cursor;
	struct fwcfg_file files[FW_CFG_MAX_FILES];
	unsigned nfiles;

	/* Memory size, in bytes, reported through FW_CFG_RAM_SIZE. Set before the
	 * guest runs: OVMF reads it during PEI and never asks again. */
	uint64_t ram_size;
	unsigned cpu_count;

	/* Counters, so a test can assert that the guest talked to the device
	 * rather than that the device happened to be registered. */
	unsigned long selects;
	unsigned long bytes_read;
};

extern const struct device_ops fwcfg_ops;

void fwcfg_init(struct fwcfg_dev *d, uint64_t ram_size, unsigned cpu_count);

/*
 * Add a file to the directory. `name` must be at most FW_CFG_NAME_LEN-1 bytes
 * and is truncated rather than rejected, because a firmware that looks up a
 * truncated name finds nothing and the failure is silent. Returns the item
 * number on success, <0 if the directory is full or the name is empty.
 */
int fwcfg_add_file(struct fwcfg_dev *d, const char *name, const void *data,
		   uint32_t size);

/*
 * Replace the contents of an existing file, or add it. fw_cfg has no notion of
 * a file growing after the guest has started, and neither does this: it must be
 * called before the vCPU runs.
 */
int fwcfg_set_file(struct fwcfg_dev *d, const char *name, const void *data,
		   uint32_t size);

/* Build the standard file set for a firmware boot at the given RAM size. */
int fwcfg_add_default_files(struct fwcfg_dev *d);

/* Serialise the file directory in the exact byte order OVMF parses. Exposed for
 * the unit test: the directory is the one structure where a byte-order slip
 * still "works" (the guest reads a plausible count and a wrong name) unless it
 * is checked byte by byte. */
size_t fwcfg_build_dir(const struct fwcfg_dev *d, uint8_t *out, size_t cap);

/* Length of the value for a numeric item, or 0 if unknown. */
uint32_t fwcfg_item_size(const struct fwcfg_dev *d, uint16_t item);

/* Copy up to `cap` bytes of the item's value starting at byte `off`. Returns
 * the number of bytes written; 0 when `off` is at or past the end.
 *
 * The offset is explicit rather than implied by a cursor because the cursor is
 * the *device's* state, and a reader that quietly restarted at zero turned every
 * fw_cfg data read into a read of the first byte -- which looks exactly like a
 * guest that cannot compare strings. */
size_t fwcfg_item_read(const struct fwcfg_dev *d, uint16_t item, uint32_t off,
		       uint8_t *out, size_t cap);

void fwcfg_destroy(struct fwcfg_dev *d);

#endif /* VMMON_FWCFG_H */
