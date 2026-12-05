/*
 * bootinfo.c - E820 map construction and serialisation.
 *
 * The layout decisions live here and nowhere else:
 *
 *   0x00000 - 0x9FBFF   usable (638 KiB, ends just below the EBDA)
 *   0xA0000 - 0xFFFFF   reserved (VGA window + BIOS ROM hole)
 *   0x100000 - top      usable
 *
 * Why 0x9FBFF and not 0xA0000: on a real PC the top of conventional memory is
 * the EBDA, and bootloaders conventionally end usable low memory just below it.
 * A kernel that trusts a map claiming 0xA0000 is RAM will scribble on the VGA
 * framebuffer the moment we emulate one.
 *
 * Everything here is byte-oriented with explicit little-endian writes: no
 * structs are memcpy'd into guest memory, so compiler padding can never leak
 * into the guest-visible layout.
 */
#include <string.h>

#include "bootinfo_build.h"
#include "log.h"

#define LOW_MEM_TOP   0x9FC00u      /* just below the EBDA */
#define VGA_HOLE_BASE 0xA0000u
#define VGA_HOLE_TOP  0x100000u     /* 1 MiB */

static void put_u32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v);
	p[1] = (uint8_t)(v >> 8);
	p[2] = (uint8_t)(v >> 16);
	p[3] = (uint8_t)(v >> 24);
}

static void put_u64(uint8_t *p, uint64_t v)
{
	put_u32(p, (uint32_t)v);
	put_u32(p + 4, (uint32_t)(v >> 32));
}

static void add(struct e820_map *m, const char *name, uint64_t base,
		uint64_t len, uint32_t type)
{
	struct e820_entry *e;

	if (m->count >= BOOTINFO_MAX_ENTRIES || len == 0)
		return;
	e = &m->entries[m->count++];
	e->name = name;
	e->base = base;
	e->len = len;
	e->type = type;
	if (type == E820_USABLE)
		m->usable_bytes += len;
}

void e820_build(struct e820_map *map, uint64_t ram_size)
{
	if (map == NULL)
		return;

	memset(map, 0, sizeof(*map));

	/* Low memory: conventional RAM below the EBDA. */
	add(map, "low memory", 0,
	    ram_size < LOW_MEM_TOP ? ram_size : LOW_MEM_TOP, E820_USABLE);

	/* The VGA/BIOS hole. Advertised even though our RAM is contiguous:
	 * a guest told this range is RAM would use it as scratch and later
	 * corrupt a framebuffer or BIOS shadow. */
	if (ram_size > VGA_HOLE_BASE) {
		uint64_t end = ram_size < VGA_HOLE_TOP ? ram_size : VGA_HOLE_TOP;

		add(map, "vga/bios hole", VGA_HOLE_BASE, end - VGA_HOLE_BASE,
		    E820_RESERVED);
	}

	/* Everything above 1 MiB. */
	if (ram_size > VGA_HOLE_TOP)
		add(map, "high memory", VGA_HOLE_TOP, ram_size - VGA_HOLE_TOP,
		    E820_USABLE);
}

size_t e820_bytes(const struct e820_map *map)
{
	if (map == NULL)
		return 0;
	return BOOTINFO_HEADER_SIZE + map->count * BOOTINFO_ENTRY_SIZE;
}

int e820_write(const struct e820_map *map, void *guest_ram, size_t ram_size)
{
	uint8_t *ram = guest_ram;
	size_t need;
	unsigned i;

	if (map == NULL || ram == NULL)
		return -1;

	need = e820_bytes(map);
	if (BOOTINFO_GPA + need > ram_size) {
		log_error("E820 map (%zu bytes at 0x%x) does not fit guest RAM",
			  need, BOOTINFO_GPA);
		return -1;
	}

	put_u32(ram + BOOTINFO_GPA, map->count);
	put_u32(ram + BOOTINFO_GPA + 4, BOOTINFO_VERSION);

	for (i = 0; i < map->count; i++) {
		uint8_t *p = ram + BOOTINFO_GPA + BOOTINFO_HEADER_SIZE +
			     i * BOOTINFO_ENTRY_SIZE;
		const struct e820_entry *e = &map->entries[i];

		put_u64(p, e->base);
		put_u64(p + 8, e->len);
		put_u32(p + 16, e->type);
		put_u32(p + 20, 0); /* ACPI 3.0 extended attributes: none */
	}

	return 0;
}
