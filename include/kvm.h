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

/*
 * Decode the IDT entry the CPU would use for `vector`.
 *
 * Why the VMM needs this: on #UD/#GP/#PF the kernel gives us the vector in
 * run->exception.exception, but nothing printable. Which handler the guest
 * installed is guest state (IDTR + IDT), so the VMM has to read it through the
 * same registered memory the guest uses -- exactly what a real CPU does.
 *
 * Returns 0 and fills offset/selector on success:
 *   present     a present descriptor exists for this vector
 *   dpl         descriptor privilege level the gate was installed with
 *   type        descriptor type (0xE interrupt gate, 0xF trap gate, ...)
 * Handles both gate sizes: 8-byte legacy gates (real/32-bit mode) and 16-byte
 * gates (64-bit mode), chosen from CS.L and EFER.LME the same way the CPU does.
 *
 * Returns -1 if the IDT is out of reachable memory.
 */
struct kvm_idt_entry {
	int present;
	int dpl;
	int type;
	uint16_t selector;
	uint32_t offset;        /* low 32 bits; always meaningful */
	uint32_t offset_high;   /* bits 63:32, 64-bit gates only */
	unsigned ist;           /* interrupt stack table index, 64-bit only */
};

int kvm_vcpu_idt_lookup(struct kvm_vcpu *vcpu, kvm_userspace_mem_t guest_base,
			uint64_t guest_base_size, unsigned vector,
			struct kvm_idt_entry *out);

/* Name of the mode the vCPU is currently in, for logs. Never NULL. */
const char *kvm_vcpu_mode_name(struct kvm_vcpu *vcpu);

/*
 * Interrupt controller: ask KVM to provide it.
 *
 * A PC has an 8259 pair, an 8254 PIT and a local APIC. Writing our own would
 * be a second, subtly different implementation of hardware KVM already
 * emulates correctly (including the in-kernel irqchip splitting incoming
 * interrupts between the local APIC and the legacy PIC). So the VMM creates
 * them and stays out of the way:
 *
 *   KVM_CREATE_IRQCHIP  - the in-kernel PIC/IOAPIC/local APIC. Without this
 *                         the guest PIC never sees an IRQ and Linux hangs
 *                         waiting for the timer.
 *   KVM_CREATE_PIT2     - the in-kernel 8254. The vCPU must exist first, so
 *                         vm.c calls this after the vCPU is created.
 *
 * Both are checked against KVM_CHECK_EXTENSION first so a host without them
 * produces "this host cannot boot Linux" rather than a raw ENOTTY.
 */
int kvm_vm_create_irqchip(struct kvm_vm *vm);

/* 8254 PIT in the kernel. `flags` may be 0; KVM_PIT_SPEAKER_DUMMY is the only
 * defined bit and we do not want it. */
int kvm_vm_create_pit2(struct kvm_vm *vm, uint32_t flags);

/*
 * Assert or deassert a legacy IRQ line.
 *
 * This is the device side of the irqchip: a device that has something for the
 * guest raises its line and lets KVM do the delivery. `irq` is 0..23 for the
 * ISA lines (1 is the PS/2 keyboard, 4 is COM1). The vCPU takes the interrupt
 * when its own state allows -- IF set, not masked in the PIC, not in service
 * already -- so raising a line the guest is not ready for is harmless and
 * correct, unlike injecting a vector directly.
 *
 * Needs KVM_CREATE_IRQCHIP to have succeeded; without an in-kernel irqchip
 * there is no line to raise.
 */
int kvm_vm_set_irq_line(struct kvm_vm *vm, uint32_t irq, int level);

/* Does this KVM have `cap` (a KVM_CAP_* number)? 1 yes, 0 no, -1 error. */
int kvm_system_cap(struct kvm_system *sys, int cap);

/*
 * The CPUID the guest will see.
 *
 * Why not leave it to KVM: KVM's default CPUID model is "whatever the host
 * CPU has", and a Linux kernel asks for features it finds there. On a host
 * with an unusual-but-enabled extension, or with x2APIC, or with a
 * hypervisor leaf that says something confusing, the kernel takes a path the
 * VMM does not provide and hangs or faults. Pinning the leaves we care about
 * is how every real VMM boots kernels reliably.
 *
 * This sets only what the boot path needs and leaves the rest at KVM's
 * defaults, so features we do not understand stay as the host reports them.
 */
int kvm_vcpu_set_cpuid(struct kvm_system *sys, struct kvm_vcpu *vcpu,
		       uint32_t phys_bits);

/*
 * Identity-map every page of guest RAM, plus the first megabyte of MMIO above
 * it, into CR3. Linux's early boot runs with paging exactly as the loader left
 * it until it builds its own tables, and it touches the zero page, the command
 * line and the initrd during that window -- so all of guest RAM has to be
 * mapped, not just the kernel image.
 *
 * The tables are written into guest RAM at `table_gpa` and use 2 MiB pages
 * (no page-table level), which is the smallest correct identity map for
 * anything up to 1 GiB. Returns 0 on success.
 */
int kvm_ident_map_guest(struct kvm_vm *vm, void *ram, size_t ram_size,
			uint64_t table_gpa);

/* Human-readable reason the last kvm.c call failed (never NULL). */
const char *kvm_last_error(void);

#endif /* VMMON_KVM_H */
