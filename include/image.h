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
int  image_load_file(const char *path, void **buf, size_t *len);
void image_free(void *buf, size_t len);

#endif /* VMMON_IMAGE_H */
