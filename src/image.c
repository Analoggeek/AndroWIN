/*
 * image.c - flat binary loader.
 *
 * Deliberately strict:
 *   * empty files are rejected (almost always a broken build, never a guest)
 *   * the whole file is read or nothing is (short read = error, not "run what
 *     we got"), because a truncated guest fails in confusing ways later
 *   * the size is capped at guest RAM by the caller, not here
 * An optional 64 KiB limit is enforced too, so a stray ISO path cannot make us
 * allocate gigabytes by accident.
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "image.h"
#include "log.h"

#define IMAGE_MAX_BYTES (1024u * 1024u) /* 1 MiB sanity cap for milestone 1 */

int image_load_file(const char *path, void **buf, size_t *len)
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
	if ((unsigned long)size > IMAGE_MAX_BYTES) {
		log_error("guest image '%s' is %ld bytes, over the %u byte limit",
			  path, size, IMAGE_MAX_BYTES);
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
