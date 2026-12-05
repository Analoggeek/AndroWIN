/*
 * kvm.h - thin wrapper over the KVM ioctl surface.
 *
 * Why a wrapper: <linux/kvm.h> is large and version-dependent. Keeping every
 * ioctl call behind this header means only kvm.c needs the kernel headers,
 * every ioctl gets its own error message, and the rest of the VMM can be
 * reasoned about (and unit-tested) without a real /dev/kvm.
 */
#ifndef VMMON_KVM_H
#define VMMON_KVM_H

#include <stddef.h>
#include <stdint.h>

#include <linux/kvm.h>

/* One per process: wraps /dev/kvm and records the API version we validated. */
struct kvm_system {
	int fd;
	int api_version;
};

/* One per guest. */
struct kvm_vm {
	int fd;
	int api_version;
};

/* One per virtual CPU. Owns the mmap'd kvm_run page. */
struct kvm_vcpu {
	int fd;
	int id;
	unsigned mmap_size;
	struct kvm_run *run; /* mapped; NULL until kvm_vcpu_run_map() */
};

/*
 * Host-side (userspace) guest physical address. This is what KVM_SET_USER_MEMORY_REGION
 * expects: a plain host pointer, not a VMA. KVM itself handles the GPA->HVA walk.
 */
typedef void *kvm_userspace_mem_t;

int  kvm_system_open(struct kvm_system *sys);
void kvm_system_close(struct kvm_system *sys);

int  kvm_vm_create(struct kvm_system *sys, struct kvm_vm *vm);
void kvm_vm_close(struct kvm_vm *vm);

int  kvm_vm_create_vcpu(struct kvm_vm *vm, int id, struct kvm_vcpu *vcpu);
void kvm_vcpu_close(struct kvm_vcpu *vcpu);

/*
 * Register guest RAM.
 *   slot      - memory slot index, 0..KVM_CAP_NR_MEMSLOTS-1
 *   guest_phys- guest physical address the region starts at
 *   host      - host pointer from mmap(MAP_ANONYMOUS)
 *   size      - must be page-aligned
 *   flags     - 0, or KVM_MEM_READONLY
 * kvm_run must be mapped before this is called (this is a KVM requirement).
 */
int kvm_vm_set_memory(struct kvm_vm *vm, unsigned slot,
		      uint64_t guest_phys, kvm_userspace_mem_t host,
		      uint64_t size, uint32_t flags);

/* Map the shared kvm_run page and size it via KVM_GET_VCPU_MMAP_SIZE. */
int  kvm_vcpu_run_map(struct kvm_vcpu *vcpu);
void kvm_vcpu_run_unmap(struct kvm_vcpu *vcpu);

int kvm_vcpu_get_regs(struct kvm_vcpu *vcpu, struct kvm_regs *regs);
int kvm_vcpu_set_regs(struct kvm_vcpu *vcpu, const struct kvm_regs *regs);
int kvm_vcpu_get_sregs(struct kvm_vcpu *vcpu, struct kvm_sregs *sregs);
int kvm_vcpu_set_sregs(struct kvm_vcpu *vcpu, const struct kvm_sregs *sregs);

/* Single KVM_RUN. Returns 0 on success (check run->exit_reason), -1 on error. */
int kvm_vcpu_run(struct kvm_vcpu *vcpu);

/* Human-readable reason the last kvm.c call failed (never NULL). */
const char *kvm_last_error(void);

#endif /* VMMON_KVM_H */
