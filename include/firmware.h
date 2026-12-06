#ifndef VMMON_FIRMWARE_H
#define VMMON_FIRMWARE_H

#include <stddef.h>
#include <stdint.h>

/*
 * firmware.h - the pflash window at the top of the 4 GiB address space.
 *
 * This is what makes a firmware boot different from a kernel boot. A bzImage is
 * entered by jumping to it; firmware is *reset into*. The first instruction is
 * fetched from linear 0xFFFFFFF0 -- the last 16 bytes of the 4 GiB space -- where
 * OVMF's reset vector sits:
 *
 *   0xFFFFFFF0: 0f 20 c0        mov  eax, cr0
 *   0xFFFFFFF3: a8 01           test al, 1        ; already protected?
 *   0xFFFFFFF5: 74 05           jz   .real
 *   0xFFFFFFF7: e9 0c ff ff ff  jmp  Main32
 *   0xFFFFFFFC: e9 f1 fe        jmp  EarlyBspInitReal16
 *
 * The CPU resets in 16-bit real mode at CS:IP = F000:FFF0, which aliases
 * 0xFFFFFFF0 because CS.base is 0xFFFF0000. Real mode can only reach that
 * address through that segment base, which is why the image is anchored to the
 * *top* of the address space rather than mapped anywhere convenient.
 *
 * Layout, from the top down:
 *
 *   0x100000000 -+-------------------------------+
 *                |  CODE  (read-only)            |  reset vector is its last
 *                |                               |  16 bytes
 *                +-------------------------------+  <- 4 GiB - code_size
 *                |  VARS  (writable, file-backed)|
 *                +-------------------------------+  <- 4 GiB - (code + vars)
 *
 * CODE is on top, not VARS: QEMU maps pflash unit 0 at the highest address and
 * unit 1 below it, and OVMF's reset vector is the end of CODE.fd. Swapping the
 * two puts 0xFF bytes -- or worse, a variable store -- at 0xFFFFFFF0, and the
 * first fetch is a triple fault with no message.
 *
 * The split exists because CODE must stay read-only while VARS takes the
 * firmware's variable writes: one writable region lets PEI's own writes corrupt
 * the image it is executing from, which fails on the second boot and not the
 * first.
 */

/* Everything in XIP flash lives in the last 16 MiB below 4 GiB. */
#define FIRMWARE_TOP_LIMIT (16ull * 1024 * 1024)

struct firmware {
	/*
	 * One flat allocation holding both halves in final relative order
	 * (VARS first, CODE above it), so a single munmap releases everything
	 * and the guest-visible layout is just offsets into it.
	 */
	uint8_t *host;
	size_t   size;

	uint64_t base;        /* guest phys of the first (lowest) byte  */
	size_t   vars_size;   /* 0 when the image is a single file       */
	size_t   code_size;

	char    *vars_path;   /* where the writable half goes back to    */
	const char *path;     /* provenance, for logs                    */
};

/*
 * Load the firmware pair and place it to end at 4 GiB.
 *
 *   code_path  the read-only half; required.
 *   vars_path  the writable half; optional. When absent the whole image is
 *              CODE and is mapped read-only: a combined image has no separate
 *              variable store, so no write to it is legitimate, and letting
 *              PEI's self-writes land corrupts the image for the next boot.
 *
 * Both sizes must be 4 KiB multiples: the guest-visible split between the two
 * regions is a page boundary, and OVMF computes its variable-store base at build
 * time from the sizes, so a rounded split would put the store in the wrong
 * place. Returns 0, or -1 with a message in the log.
 */
int  firmware_load(struct firmware *fw, const char *code_path,
		   const char *vars_path);

/* Guest physical address of the first VARS byte (== firmware_base). */
uint64_t firmware_base(const struct firmware *fw);

/* Guest physical address of the first CODE byte. */
uint64_t firmware_code_base(const struct firmware *fw);

/*
 * Register both halves with KVM.
 *
 * Two memory slots, not one: CODE is mapped KVM_MEM_READONLY and VARS is not,
 * and a single slot can only have one policy. Returns 0, or -1.
 */
struct kvm_vm;

int  firmware_map(struct firmware *fw, struct kvm_vm *vm, unsigned vars_slot,
		  unsigned code_slot);

/* True when the CPU's reset vector lands on something that looks like OVMF's. */
int  firmware_reset_vector_ok(const struct firmware *fw);

/* Reset vector address, for logs and the check above. */
#define FIRMWARE_RESET_VECTOR 0xFFFFFFF0ull

/* Write the VARS half back to its file if the guest changed it. */
int  firmware_sync_vars(struct firmware *fw);

void firmware_close(struct firmware *fw);

#endif /* VMMON_FIRMWARE_H */
