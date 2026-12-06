#ifndef VMMON_IMAGE_H
#define VMMON_IMAGE_H

#include <stddef.h>

/*
 * image.h - load a flat guest binary from the host filesystem.
 *
 * A "flat binary" is what NASM's -f bin produces: raw bytes, no headers, no
 * relocations. Everything is loaded at a fixed guest address decided by the
 * caller (0x7C00 for now).
 *
 * The buffer is malloc'd and must be released with image_free().
 */
/*
 * Load a flat payload (boot sector, test guest). Capped at 1 MiB.
 */
int  image_load_file(const char *path, void **buf, size_t *len);

/*
 * Load a Linux bzImage. Same guarantees, but the cap is 64 MiB: a defconfig
 * bzImage is already ~1.8 MiB, so the payload cap would reject real kernels.
 * Kept separate on purpose -- widening image_load_file() would remove the
 * protection a boot sector needs.
 */
int  image_load_kernel_file(const char *path, void **buf, size_t *len);

/*
 * Load an initramfs. Capped at 256 MiB: a real initramfs is tens of MiB at
 * most, and the cap has to stay under the smallest RAM size (-m 16) minus the
 * kernel so a too-big ramdisk is a message, not an out-of-memory kill.
 */
int  image_load_initrd_file(const char *path, void **buf, size_t *len);

void image_free(void *buf, size_t len);

#endif /* VMMON_IMAGE_H */
