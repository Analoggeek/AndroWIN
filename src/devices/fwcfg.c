/*
 * devices/fwcfg.c - QEMU's firmware configuration device (ports 0x510/0x511).
 *
 * Two ports carry a whole table of named blobs: a 16-bit selector says which
 * item is current, and reads from the data port walk that item one byte at a
 * time. Everything OVMF knows before it has a memory map -- how much RAM there
 * is, how many CPUs, where its own flash was mapped -- arrives through here.
 *
 * Design notes that are not obvious from the protocol:
 *
 *  - The cursor is device state, not an address. A selector write resets it to
 *    zero, and every data read advances it. Reading off the end of an item
 *    returns 0x00 rather than wrapping: a guest that over-reads gets zeroes,
 *    which is what the real device does, and it keeps a length bug in the guest
 *    from looking like valid data.
 *
 *  - Numeric items are a handful of bytes and are materialised on demand in
 *    native byte order, then swapped on the way out. Files are blobs already in
 *    wire order (see fwcfg_add_file callers).
 *
 *  - The file directory is rebuilt whenever a file is added and served from one
 *    buffer, so the guest can read it in any order and in any number of chunks.
 *    OVMF reads it twice on some paths and a device that generated it lazily
 *    would have to be careful not to interleave the two reads; buffering it
 *    removes the whole class of bug.
 *
 *  - No DMA, and the version item says so. See fwcfg.h.
 */
#include <stdlib.h>
#include <string.h>

#include "fwcfg.h"
#include "log.h"
#include "vm.h"

static uint64_t be64(uint64_t v)
{
	uint64_t r;
	uint8_t b[8];
	int i;

	for (i = 0; i < 8; i++)
		b[i] = (uint8_t)(v >> (56 - 8 * i));
	memcpy(&r, b, 8);
	return r;
}

static uint32_t be32(uint32_t v)
{
	return ((uint32_t)(v & 0xFF) << 24) | ((uint32_t)(v & 0xFF00) << 8) |
	       ((uint32_t)(v >> 8) & 0xFF00) | ((uint32_t)(v >> 24) & 0xFF);
}

void fwcfg_init(struct fwcfg_dev *d, uint64_t ram_size, unsigned cpu_count)
{
	if (d == NULL)
		return;
	memset(d, 0, sizeof(*d));
	d->ram_size = ram_size;
	d->cpu_count = cpu_count == 0 ? 1 : cpu_count;
	d->selector = 0;
	d->cursor = 0;
}

void fwcfg_destroy(struct fwcfg_dev *d)
{
	unsigned i;

	if (d == NULL)
		return;
	for (i = 0; i < d->nfiles; i++) {
		if (d->files[i].owns_data)
			free(d->files[i].data);
		d->files[i].data = NULL;
	}
	d->nfiles = 0;
}

static struct fwcfg_file *find_file(struct fwcfg_dev *d, const char *name)
{
	unsigned i;

	for (i = 0; i < d->nfiles; i++)
		if (strncmp(d->files[i].name, name, FW_CFG_NAME_LEN) == 0)
			return &d->files[i];
	return NULL;
}

int fwcfg_add_file(struct fwcfg_dev *d, const char *name, const void *data,
		   uint32_t size)
{
	struct fwcfg_file *f;

	if (d == NULL || name == NULL || name[0] == '\0')
		return -1;
	if (d->nfiles >= FW_CFG_MAX_FILES) {
		log_error("fw_cfg: directory full, cannot add '%s'", name);
		return -1;
	}
	if (find_file(d, name) != NULL) {
		log_error("fw_cfg: duplicate file '%s'", name);
		return -1;
	}
	f = &d->files[d->nfiles];
	memset(f, 0, sizeof(*f));
	/* A truncated name is worse than a rejected one: the guest looks up the
	 * full name, finds nothing, and boots without the data it needed. */
	if (strlen(name) >= FW_CFG_NAME_LEN) {
		log_error("fw_cfg: file name '%s' is longer than %d bytes", name,
			  FW_CFG_NAME_LEN - 1);
		return -1;
	}
	strcpy(f->name, name);
	f->item = (uint16_t)(FW_CFG_FILE_FIRST + d->nfiles);
	f->data = malloc(size == 0 ? 1 : size);
	if (f->data == NULL) {
		log_error("fw_cfg: out of memory for '%s' (%u bytes)", name,
			  (unsigned)size);
		return -1;
	}
	if (size > 0 && data != NULL)
		memcpy(f->data, data, size);
	f->size = size;
	f->owns_data = 1;
	d->nfiles++;
	return f->item;
}

int fwcfg_set_file(struct fwcfg_dev *d, const char *name, const void *data,
		   uint32_t size)
{
	struct fwcfg_file *f = find_file(d, name);

	if (f == NULL)
		return fwcfg_add_file(d, name, data, size);
	if (f->owns_data)
		free(f->data);
	f->data = malloc(size == 0 ? 1 : size);
	if (f->data == NULL)
		return -1;
	if (size > 0 && data != NULL)
		memcpy(f->data, data, size);
	else if (size > 0)
		memset(f->data, 0, size);
	f->size = size;
	f->owns_data = 1;
	return f->item;
}

size_t fwcfg_build_dir(const struct fwcfg_dev *d, uint8_t *out, size_t cap)
{
	size_t need = 4 + (size_t)d->nfiles *
			  (4 + 2 + 2 + FW_CFG_NAME_LEN);
	uint32_t count = be32(d->nfiles);
	size_t off = 0;
	unsigned i;

	if (out == NULL || cap < need)
		return 0;
	memcpy(out + off, &count, 4);
	off += 4;
	for (i = 0; i < d->nfiles; i++) {
		const struct fwcfg_file *f = &d->files[i];
		/* Written byte by byte, big-endian, rather than through a
		 * byte-swapped integer: the two are only the same thing on a
		 * little-endian host, and the whole reason this file has a
		 * byte-order comment at the top is that the mistake here is
		 * invisible. */
		out[off + 0] = (uint8_t)(f->size >> 24);
		out[off + 1] = (uint8_t)(f->size >> 16);
		out[off + 2] = (uint8_t)(f->size >> 8);
		out[off + 3] = (uint8_t)f->size;
		out[off + 4] = (uint8_t)(f->item >> 8);
		out[off + 5] = (uint8_t)f->item;
		out[off + 6] = 0;	/* reserved */
		out[off + 7] = 0;
		off += 8;
		memset(out + off, 0, FW_CFG_NAME_LEN);
		memcpy(out + off, f->name, strlen(f->name));
		off += FW_CFG_NAME_LEN;
	}
	return off;
}

/* Copy src[off .. off+cap) with the end clamped to len. One helper, because
 * every item is read the same way and the clamping is the part that is easy to
 * get wrong once and then wrong everywhere. */
static size_t slice(const uint8_t *src, uint32_t len, uint32_t off,
		    uint8_t *out, size_t cap)
{
	size_t n;

	if (off >= len)
		return 0;
	n = len - off;
	if (n > cap)
		n = cap;
	memcpy(out, src + off, n);
	return n;
}

uint32_t fwcfg_item_size(const struct fwcfg_dev *d, uint16_t item)
{
	struct fwcfg_file *f;

	switch (item) {
	case FW_CFG_SIGNATURE: return 4;
	case FW_CFG_VERSION:   return 4;
	case FW_CFG_SYSTEM_UUID: return 16;
	case FW_CFG_RAM_SIZE:  return 8;
	case FW_CFG_NB_CPUS:   return 2;
	case FW_CFG_FILE_DIR:  return d == NULL ? 0 :
		(uint32_t)(4 + (size_t)d->nfiles *
			   (4 + 2 + 2 + FW_CFG_NAME_LEN));
	default: break;
	}
	if (d == NULL)
		return 0;
	f = find_file((struct fwcfg_dev *)d, "");
	(void)f;
	for (unsigned i = 0; i < d->nfiles; i++)
		if (d->files[i].item == item)
			return d->files[i].size;
	return 0;
}

size_t fwcfg_item_read(const struct fwcfg_dev *d, uint16_t item, uint32_t off,
		       uint8_t *out, size_t cap)
{
	size_t n;

	if (d == NULL || out == NULL || cap == 0)
		return 0;
	switch (item) {
	case FW_CFG_SIGNATURE: {
		/* "QEMU", in wire order. OVMF compares the first four bytes of
		 * the data port against this string and nothing else. */
		static const uint8_t sig[4] = { 'Q', 'E', 'M', 'U' };
		return slice(sig, 4, off, out, cap);
	}
	case FW_CFG_VERSION: {
		uint32_t v = be32(FW_CFG_VERSION_NO_DMA);
		return slice((const uint8_t *)&v, 4, off, out, cap);
	}
	case FW_CFG_SYSTEM_UUID: {
		/* A fixed UUID. It identifies the machine, so a fixed one is
		 * right for a VMM that has no machine identity yet; all zeroes
		 * would be read as "not provided". */
		static const uint8_t uuid[16] = {
			0x4d, 0x56, 0x4d, 0x4f, 0x4e, 0x2d, 0x41, 0x6e,
			0x64, 0x72, 0x6f, 0x57, 0x49, 0x4e, 0x30, 0x31
		};
		return slice(uuid, 16, off, out, cap);
	}
	case FW_CFG_RAM_SIZE: {
		uint64_t v = be64(d->ram_size);
		return slice((const uint8_t *)&v, 8, off, out, cap);
	}
	case FW_CFG_NB_CPUS: {
		uint16_t v = (uint16_t)((d->cpu_count >> 8) |
					(d->cpu_count << 8));
		return slice((const uint8_t *)&v, 2, off, out, cap);
	}
	case FW_CFG_FILE_DIR: {
		size_t need = fwcfg_item_size(d, item);
		uint8_t *tmp;

		if (need == 0 || off >= need)
			return 0;
		tmp = malloc(need);
		if (tmp == NULL)
			return 0;
		fwcfg_build_dir(d, tmp, need);
		n = slice(tmp, need, off, out, cap);
		free(tmp);
		return n;
	}
	default: break;
	}
	for (unsigned i = 0; i < d->nfiles; i++) {
		if (d->files[i].item != item)
			continue;
		if (d->files[i].data == NULL)
			return 0;
		return slice(d->files[i].data, d->files[i].size, off, out, cap);
	}
	return 0;
}

static int fwcfg_dev_init(struct vm *vm, void *dev)
{
	(void)vm;
	if (dev == NULL)
		return -1;
	return 0;
}

static void fwcfg_dev_pio_out(struct vm *vm, void *dev, uint16_t port, int width,
			      uint32_t value)
{
	struct fwcfg_dev *d = dev;

	(void)vm;
	/* One register in the window is written and one is read; the write
	 * path is the selector only, whatever width the guest used. */
	(void)width;
	if (d == NULL)
		return;
	if (port != FW_CFG_IO_SELECTOR)
		return;
	/* The selector is 16 bits wide. A wider write is a guest bug, but the
	 * low 16 bits are still the item it meant. */
	d->selector = (uint16_t)(value & 0xFFFF);
	d->cursor = 0;
	d->selects++;
	log_msg(LOG_TRACE, "fw_cfg: select item 0x%04x", d->selector);
}

static uint32_t fwcfg_dev_pio_in(struct vm *vm, void *dev, uint16_t port,
				 int width)
{
	struct fwcfg_dev *d = dev;
	uint8_t b[4] = { 0, 0, 0, 0 };
	uint32_t size, off, v = 0;
	int i;

	(void)vm;
	if (d == NULL || port != FW_CFG_IO_DATA)
		return 0;

	/* One data-port read advances the cursor by the access width, and a
	 * wider read is the guest asking for that many consecutive bytes. Past
	 * the end of the item the answer is zero -- not a wrap, and not the
	 * start of the next item. */
	size = fwcfg_item_size(d, d->selector);
	off = d->cursor;
	{
		uint8_t chunk[8];
		size_t n = fwcfg_item_read(d, d->selector, off, chunk,
					   (size_t)(width < 4 ? width : 4));

		(void)size;
		for (i = 0; i < (int)n && i < 4; i++)
			b[i] = chunk[i];
	}
	for (i = 0; i < width && i < 4; i++)
		v |= (uint32_t)b[i] << (8 * i);
	d->cursor = off + (uint32_t)width;
	d->bytes_read += (unsigned long)width;
	return v;
}

static void fwcfg_dev_destroy(struct vm *vm, void *dev)
{
	(void)vm;
	fwcfg_destroy((struct fwcfg_dev *)dev);
}

const struct device_ops fwcfg_ops = {
	.name = "fw_cfg-0x510",
	/* Both registers, one window: the selector at +0 and the data port at
	 * +1. Claiming the pair is what stops 0x511 from being offered to any
	 * other device. */
	.pio_base = FW_CFG_IO_SELECTOR,
	.pio_count = 2,
	.init = fwcfg_dev_init,
	.pio_out = fwcfg_dev_pio_out,
	.pio_in = fwcfg_dev_pio_in,
	.destroy = fwcfg_dev_destroy,
};
