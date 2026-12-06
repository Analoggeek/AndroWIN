/*
 * firmware.c - loading and placing a pflash image at the top of 4 GiB.
 *
 * Every awkward line here follows from one fact: the reset vector must be the
 * *last 16 bytes* of the 4 GiB address space. So placement is always "where
 * does this file end", and every size that reaches KVM has to be a whole number
 * of pages, because that is the only thing a memory slot can be.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include "firmware.h"
#include "kvm.h"
#include "log.h"
#include "vm.h"

#define GIB4 (1ull << 32)

/* Read a whole file. Returns a private read-only mapping, or NULL. */
static uint8_t *slurp(const char *path, size_t *size_out)
{
	struct stat st;
	uint8_t *p;
	int fd;

	fd = open(path, O_RDONLY);
	if (fd < 0) {
		log_error("firmware: open %s: %s", path, strerror(errno));
		return NULL;
	}
	if (fstat(fd, &st) < 0) {
		log_error("firmware: stat %s: %s", path, strerror(errno));
		close(fd);
		return NULL;
	}
	if (!S_ISREG(st.st_mode) || st.st_size <= 0) {
		log_error("firmware: %s is not a non-empty regular file", path);
		close(fd);
		return NULL;
	}
	p = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
	if (p == MAP_FAILED) {
		log_error("firmware: mmap %s: %s", path, strerror(errno));
		close(fd);
		return NULL;
	}
	/* The mapping keeps the pages alive; holding the descriptor would
	 * additionally lock the file against replacement. */
	close(fd);
	*size_out = (size_t)st.st_size;
	return p;
}

uint64_t firmware_base(const struct firmware *fw)
{
	if (fw == NULL || fw->size == 0)
		return 0;
	return fw->base;
}

uint64_t firmware_code_base(const struct firmware *fw)
{
	if (fw == NULL || fw->size == 0)
		return 0;
	return GIB4 - fw->code_size;
}

int firmware_load(struct firmware *fw, const char *code_path,
		  const char *vars_path)
{
	uint8_t *code = NULL, *vars = NULL;
	size_t code_size = 0, vars_size = 0;
	size_t total;
	uint8_t *flat;

	if (fw == NULL || code_path == NULL)
		return -1;
	memset(fw, 0, sizeof(*fw));

	code = slurp(code_path, &code_size);
	if (code == NULL)
		return -1;
	if (vars_path != NULL) {
		vars = slurp(vars_path, &vars_size);
		if (vars == NULL)
			goto fail;
	}

	total = code_size + vars_size;
	if (total == 0 || total > FIRMWARE_TOP_LIMIT || total > GIB4) {
		log_error("firmware: %zu bytes is not a plausible pflash image "
			  "(limit %llu MiB, anchored to end at 4 GiB)",
			  total, (unsigned long long)(FIRMWARE_TOP_LIMIT >> 20));
		goto fail;
	}
	/*
	 * The CODE/VARS boundary becomes a KVM memory-slot boundary, and slots
	 * are page-granular. OVMF computes its variable-store base at build time
	 * from the flash sizes, so silently rounding the split would put the
	 * store somewhere the firmware does not look for it: a boot that reports
	 * no variables rather than an error.
	 */
	if ((code_size & 0xFFF) != 0 || (vars_size & 0xFFF) != 0) {
		log_error("firmware: CODE (%zu) and VARS (%zu) sizes must both be "
			  "multiples of 4096, because the split becomes a memory "
			  "slot boundary", code_size, vars_size);
		goto fail;
	}

	/*
	 * One allocation, VARS low and CODE high, which is the guest-visible
	 * order from the top of memory downwards. A single mapping means one
	 * munmap on teardown and no way for the two halves to drift apart.
	 */
	flat = mmap(NULL, total, PROT_READ | PROT_WRITE,
		    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (flat == MAP_FAILED) {
		log_error("firmware: mmap %zu bytes: %s", total, strerror(errno));
		goto fail;
	}
	if (vars_size > 0)
		memcpy(flat, vars, vars_size);
	memcpy(flat + vars_size, code, code_size);

	fw->host = flat;
	fw->size = total;
	fw->base = GIB4 - total;
	fw->vars_size = vars_size;
	fw->code_size = code_size;
	fw->path = code_path;

	if (vars_path != NULL) {
		size_t n = strlen(vars_path) + 1;

		fw->vars_path = malloc(n);
		if (fw->vars_path == NULL) {
			log_error("firmware: out of memory for the VARS path");
			munmap(flat, total);
			fw->host = NULL;
			goto fail;
		}
		memcpy(fw->vars_path, vars_path, n);
	}

	log_info("firmware: %zu bytes at 0x%llx..0x%llx", total,
		 (unsigned long long)fw->base,
		 (unsigned long long)(GIB4 - 1));
	if (vars_size > 0)
		log_info("firmware:   VARS %zu bytes at 0x%llx (writable, "
			 "file-backed), CODE %zu bytes at 0x%llx (read-only)",
			 vars_size, (unsigned long long)fw->base, code_size,
			 (unsigned long long)firmware_code_base(fw));
	else
		log_info("firmware:   combined image, %zu bytes read-only "
			 "(no separate variable store)", code_size);

	munmap(code, code_size);
	if (vars != NULL)
		munmap(vars, vars_size);
	return 0;

fail:
	if (code != NULL)
		munmap(code, code_size);
	if (vars != NULL)
		munmap(vars, vars_size);
	return -1;
}

int firmware_map(struct firmware *fw, struct kvm_vm *vm, unsigned vars_slot,
		 unsigned code_slot)
{
	uint64_t code_base;

	if (fw == NULL || fw->host == NULL || fw->size == 0)
		return -1;
	code_base = firmware_code_base(fw);

	/*
	 * KVM wants a whole number of pages per slot. The base is page-aligned
	 * by construction (firmware_load rejects non-page sizes), so the sizes
	 * go through unchanged.
	 */
	if (fw->vars_size > 0) {
		if (kvm_vm_set_memory(vm, vars_slot,
				      fw->base, (kvm_userspace_mem_t)fw->host,
				      (uint64_t)fw->vars_size, 0) < 0)
			return -1;
		if (kvm_vm_set_memory(vm, code_slot,
				      code_base,
				      (kvm_userspace_mem_t)(fw->host + fw->vars_size),
				      (uint64_t)fw->code_size,
				      KVM_MEM_READONLY) < 0)
			return -1;
	} else {
		/*
		 * A combined image is still read-only.
		 *
		 * The tempting alternative -- map it writable, since a combined
		 * OVMF.fd contains its own variable store -- is the bug this
		 * milestone exists to avoid: OVMF's PEI writes to its own image,
		 * and letting those writes land corrupts the flash for the next
		 * boot with no message at all. If a combined image is ever used
		 * with real variables, the split has to be a separate VARS file,
		 * not a widened writable range.
		 */
		if (kvm_vm_set_memory(vm, code_slot, fw->base,
				      (kvm_userspace_mem_t)fw->host,
				      (uint64_t)fw->size,
				      KVM_MEM_READONLY) < 0)
			return -1;
	}
	return 0;
}

int firmware_reset_vector_ok(const struct firmware *fw)
{
	const uint8_t *v;
	uint64_t off, code_base;

	if (fw == NULL || fw->host == NULL || fw->code_size == 0)
		return 0;
	code_base = firmware_code_base(fw);
	if (FIRMWARE_RESET_VECTOR < code_base)
		return 0;
	off = FIRMWARE_RESET_VECTOR - code_base;
	if (off + 16 > fw->code_size)
		return 0;
	v = fw->host + fw->vars_size + off;

	/*
	 * Not a signature -- any 16 bytes can be there -- but OVMF's reset
	 * vector is recognisable, and checking it catches the two mistakes that
	 * actually happen: the image is not placed to end at 4 GiB, or CODE and
	 * VARS are the wrong way round (in which case 0xFF or variable-store
	 * bytes appear at 0xFFFFFFF0 and the first fetch triple-faults with no
	 * message at all).
	 */
	if (v[0] == 0x0F && v[1] == 0x20 && v[2] == 0xC0)
		return 1;       /* mov eax, cr0 */
	/* The common prefixes are all legitimate first bytes: 0x66 is how a
	 * 32-bit far jump is encoded (needed to reach a body above 64 KiB), and a
	 * reset vector is allowed to start with any of these. */
	if (v[0] == 0xE9 || v[0] == 0xEB || v[0] == 0x90 || v[0] == 0xEA ||
	    v[0] == 0x66 || v[0] == 0x2E || v[0] == 0xF3)
		return 1;
	log_warn("firmware: reset vector at 0x%llx starts with %02x %02x %02x, "
		 "which is not an OVMF reset vector -- the image is probably "
		 "not a top-of-4GiB pflash image, or CODE and VARS are swapped",
		 (unsigned long long)FIRMWARE_RESET_VECTOR, v[0], v[1], v[2]);
	return 0;
}

int firmware_sync_vars(struct firmware *fw)
{
	int fd;
	size_t off = 0;
	ssize_t n;

	if (fw == NULL || fw->host == NULL || fw->vars_path == NULL)
		return 0;

	fd = open(fw->vars_path, O_WRONLY | O_CREAT, 0644);
	if (fd < 0) {
		log_error("firmware: open %s for write-back: %s", fw->vars_path,
			  strerror(errno));
		return -1;
	}
	while (off < fw->vars_size) {
		n = write(fd, fw->host + off, fw->vars_size - off);
		if (n <= 0) {
			log_error("firmware: write %s: %s", fw->vars_path,
				  n == 0 ? "short write" : strerror(errno));
			close(fd);
			return -1;
		}
		off += (size_t)n;
	}
	if (close(fd) < 0) {
		log_error("firmware: close %s: %s", fw->vars_path,
			  strerror(errno));
		return -1;
	}
	log_info("firmware: wrote the %zu-byte VARS half back to %s",
		 fw->vars_size, fw->vars_path);
	return 0;
}

void firmware_close(struct firmware *fw)
{
	if (fw == NULL)
		return;
	if (fw->host != NULL) {
		munmap(fw->host, fw->size);
		fw->host = NULL;
	}
	free(fw->vars_path);
	fw->vars_path = NULL;
	fw->size = 0;
}
