/*
 * image.c - flat binary loader.
 *
 * Deliberately strict:
 *   * empty files are rejected (almost always a broken build, never a guest)
 *   * the whole file is read or nothing is (short read = error, not "run what
 *     we got"), because a truncated guest fails in confusing ways later
 *   * a sanity cap keeps a stray ISO path from making us allocate gigabytes
 *     by accident. The cap is per-caller: a boot sector payload is a few
 *     hundred bytes, while a compressed bzImage is legitimately a few MiB, and
 *     one limit for both would either reject real kernels or stop protecting
 *     the 512-byte case.
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "image.h"
#include "log.h"

/* Default cap for guest payloads: still generous for a boot sector. */
#define IMAGE_MAX_BYTES (1024u * 1024u)
/* Cap for a Linux bzImage; a defconfig build is ~1.8 MiB, so 64 MiB leaves
 * room for a distributor kernel without letting a stray path allocate GBs. */
#define IMAGE_MAX_KERNEL_BYTES (64u * 1024u * 1024u)
/* Cap for an initramfs. Anything bigger is not a ramdisk we can load: the
 * kernel unpacks it into RAM, where it has to fit next to the kernel. */
#define IMAGE_MAX_INITRD_BYTES (256u * 1024u * 1024u)

static int image_load_capped(const char *path, void **buf, size_t *len,
			     unsigned long cap, const char *what)
{
	FILE *f;
	long size;
	void *data;

	if (path == NULL || buf == NULL || len == NULL) {
		errno = EINVAL;
		return -1;
	}

	f = fopen(path, "rb");
	if (f == NULL) {
		log_error("cannot open guest image '%s': %s", path,
			  strerror(errno));
		return -1;
	}

	if (fseek(f, 0, SEEK_END) != 0) {
		log_error("cannot seek '%s': %s", path, strerror(errno));
		fclose(f);
		return -1;
	}
	size = ftell(f);
	if (size < 0) {
		log_error("cannot size '%s': %s", path, strerror(errno));
		fclose(f);
		return -1;
	}
	rewind(f);

	if (size == 0) {
		log_error("guest image '%s' is empty (did the guest build fail?)",
			  path);
		fclose(f);
		return -1;
	}
	if ((unsigned long)size > cap) {
		log_error("%s '%s' is %ld bytes, over the %lu byte limit",
			  what, path, size, cap);
		fclose(f);
		return -1;
	}

	data = malloc((size_t)size);
	if (data == NULL) {
		log_error("out of memory loading '%s'", path);
		fclose(f);
		return -1;
	}

	if (fread(data, 1, (size_t)size, f) != (size_t)size) {
		log_error("short read on '%s'", path);
		free(data);
		fclose(f);
		return -1;
	}
	fclose(f);

	*buf = data;
	*len = (size_t)size;
	return 0;
}

void image_free(void *buf, size_t len)
{
	(void)len;
	free(buf);
}

/*
 * Two entry points over one implementation. The kernel loader must not be
 * subject to the boot-sector cap, and the boot-sector path must not quietly
 * accept a multi-megabyte file because the kernel needed a bigger ceiling.
 */
int image_load_file(const char *path, void **buf, size_t *len)
{
	return image_load_capped(path, buf, len, IMAGE_MAX_BYTES, "guest image");
}

int image_load_kernel_file(const char *path, void **buf, size_t *len)
{
	return image_load_capped(path, buf, len, IMAGE_MAX_KERNEL_BYTES,
				 "kernel image");
}

int image_load_initrd_file(const char *path, void **buf, size_t *len)
{
	return image_load_capped(path, buf, len, IMAGE_MAX_INITRD_BYTES,
				 "initramfs");
}
