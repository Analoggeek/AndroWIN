/*
 * bootimage.c - boot image validation.
 *
 * All policy about how big / how aligned a boot image may be lives here, so the
 * loader in vm.c reads as "check, place, describe" with no magic numbers.
 */
#include <stddef.h>
#include <stdint.h>

#include "bootimage.h"
#include "bootinfo.h"

enum bootimage_status bootimage_check(const void *image, size_t len)
{
	const uint8_t *bytes = image;

	if (image == NULL || len < MBR_SIZE)
		return BOOTIMAGE_TOO_SHORT;
	if (len > BOOT_IMAGE_MAX)
		return BOOTIMAGE_TOO_BIG;

	/* The signature lives in the last two bytes of the first sector, little
	 * endian 0xAA55 -> 0x55 then 0xAA. Read byte by byte: the image may be
	 * placed at an arbitrary host alignment and a 16-bit load through a
	 * misaligned pointer is undefined behaviour. */
	if (bytes[510] != 0x55 || bytes[511] != 0xAA)
		return BOOTIMAGE_NO_SIGNATURE;

	return BOOTIMAGE_OK;
}

const char *bootimage_status_name(enum bootimage_status st)
{
	switch (st) {
	case BOOTIMAGE_OK:
		return "ok";
	case BOOTIMAGE_TOO_SHORT:
		return "image is smaller than one 512-byte sector";
	case BOOTIMAGE_TOO_BIG:
		return "image is larger than the 1 MiB boot window";
	case BOOTIMAGE_NO_SIGNATURE:
		return "missing boot signature 0x55AA at offset 510";
	}
	return "unknown";
}

unsigned bootimage_last_sector(size_t len)
{
	if (len == 0)
		return 0;
	return (unsigned)((len + BOOT_SECTOR_SIZE - 1) / BOOT_SECTOR_SIZE) - 1;
}
