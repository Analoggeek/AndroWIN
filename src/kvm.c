/*
 * kvm.c - every KVM ioctl in the project goes through this file.
 *
 * Design decisions:
 *   * fd fields are initialised to -1 by the *_init helpers so close paths are
 *     safe to call on a half-built VM (error handling stays linear).
 *   * kvm_last_error() returns a static string because these are all
 *     "cannot continue" errors: we log once and unwind, we do not race.
 *   * kvm_run is mmap'd before KVM_SET_USER_MEMORY_REGION, as required by the
 *     kernel (the run page is what carries the memory-region pointers out).
 *   * No-ops on non-x86 are rejected at compile time: this VMM is x86-64 only.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include "kvm.h"
#include "log.h"

#ifndef __x86_64__
#error "vmmon targets x86-64 KVM only"
#endif

#define KVM_DEVICE "/dev/kvm"

static char g_last_error[256] = "no error";

static void set_error(const char *what)
{
	snprintf(g_last_error, sizeof(g_last_error), "%s: %s", what,
		 strerror(errno));
}

const char *kvm_last_error(void)
{
	return g_last_error;
}

static int kvm_ioctl(int fd, unsigned long req, void *arg, const char *what)
{
	if (ioctl(fd, req, arg) < 0) {
		set_error(what);
		return -1;
	}
	return 0;
}

int kvm_system_open(struct kvm_system *sys)
{
	int version;

	if (sys == NULL)
		return -1;

	sys->fd = -1;
	sys->api_version = 0;

	sys->fd = open(KVM_DEVICE, O_RDWR | O_CLOEXEC);
	if (sys->fd < 0) {
		set_error("open " KVM_DEVICE);
		return -1;
	}

	version = ioctl(sys->fd, KVM_GET_API_VERSION, 0);
	if (version < 0) {
		set_error("KVM_GET_API_VERSION");
		kvm_system_close(sys);
		return -1;
	}

	/*
	 * A mismatched API version means headers and driver disagree. Refusing to
	 * run is deliberate: an unknown ABI corrupts guests silently.
	 */
	if (version != KVM_API_VERSION) {
		snprintf(g_last_error, sizeof(g_last_error),
			 "KVM API version %d, headers expect %d (install matching "
			 "linux-headers)", version, KVM_API_VERSION);
		kvm_system_close(sys);
		return -1;
	}

	sys->api_version = version;

	/*
	 * Long mode needs hardware support; there is no emulation fallback. We
	 * only get here on x86-64 (compile-time #error above), so the vCPU can
	 * always enter long mode -- but say so in the trace, because "guest
	 * triple faults when it enables paging" is almost always a host that
	 * cannot do 64-bit guests (32-bit-only CPU, or nested VM without the
	 * feature exposed).
	 */
	log_info("kvm: API %d, long mode available (x86-64 host)", version);
	return 0;
}

void kvm_system_close(struct kvm_system *sys)
{
	if (sys != NULL && sys->fd >= 0) {
		close(sys->fd);
		sys->fd = -1;
	}
}

int kvm_vm_create(struct kvm_system *sys, struct kvm_vm *vm)
{
	if (sys == NULL || vm == NULL || sys->fd < 0)
		return -1;

	vm->fd = -1;
	vm->api_version = sys->api_version;

	vm->fd = ioctl(sys->fd, KVM_CREATE_VM, 0);
	if (vm->fd < 0) {
		set_error("KVM_CREATE_VM");
		return -1;
	}
	log_debug("kvm: VM created (fd %d)", vm->fd);
	return 0;
}

void kvm_vm_close(struct kvm_vm *vm)
{
	if (vm != NULL && vm->fd >= 0) {
		close(vm->fd);
		vm->fd = -1;
	}
}

int kvm_vm_create_vcpu(struct kvm_vm *vm, int id, struct kvm_vcpu *vcpu)
{
	if (vm == NULL || vcpu == NULL || vm->fd < 0)
		return -1;

	vcpu->fd = -1;
	vcpu->run = NULL;
	vcpu->mmap_size = 0;
	vcpu->id = id;

	vcpu->fd = ioctl(vm->fd, KVM_CREATE_VCPU, (unsigned long)id);
	if (vcpu->fd < 0) {
		set_error("KVM_CREATE_VCPU");
		return -1;
	}
	log_debug("kvm: vCPU %d created (fd %d)", id, vcpu->fd);
	return 0;
}

void kvm_vcpu_close(struct kvm_vcpu *vcpu)
{
	if (vcpu == NULL)
		return;
	kvm_vcpu_run_unmap(vcpu);
	if (vcpu->fd >= 0) {
		close(vcpu->fd);
		vcpu->fd = -1;
	}
}

int kvm_vcpu_run_map(struct kvm_vcpu *vcpu)
{
	int size;

	if (vcpu == NULL || vcpu->fd < 0)
		return -1;

	size = ioctl(vcpu->fd, KVM_GET_VCPU_MMAP_SIZE, 0);
	if (size <= 0) {
		set_error("KVM_GET_VCPU_MMAP_SIZE");
		return -1;
	}

	vcpu->mmap_size = (unsigned)size;
	vcpu->run = mmap(NULL, (size_t)size, PROT_READ | PROT_WRITE,
			 MAP_SHARED, vcpu->fd, 0);
	if (vcpu->run == MAP_FAILED) {
		vcpu->run = NULL;
		set_error("mmap(kvm_run)");
		return -1;
	}
	log_debug("kvm: kvm_run mapped at %p (%u bytes)", (void *)vcpu->run,
		  vcpu->mmap_size);
	return 0;
}

void kvm_vcpu_run_unmap(struct kvm_vcpu *vcpu)
{
	if (vcpu != NULL && vcpu->run != NULL) {
		munmap(vcpu->run, vcpu->mmap_size);
		vcpu->run = NULL;
	}
}

int kvm_vm_set_memory(struct kvm_vm *vm, unsigned slot,
		      uint64_t guest_phys, kvm_userspace_mem_t host,
		      uint64_t size, uint32_t flags)
{
	struct kvm_userspace_memory_region region;

	if (vm == NULL || vm->fd < 0 || host == NULL || size == 0)
		return -1;

	memset(&region, 0, sizeof(region));
	region.slot = slot;
	region.flags = flags;
	region.guest_phys_addr = guest_phys;
	region.memory_size = size;
	region.userspace_addr = (uint64_t)(uintptr_t)host;

	if (kvm_ioctl(vm->fd, KVM_SET_USER_MEMORY_REGION, &region,
		      "KVM_SET_USER_MEMORY_REGION") < 0)
		return -1;

	log_debug("kvm: %llu KiB registered at guest phys 0x%llx (slot %u)",
		  (unsigned long long)(size / 1024),
		  (unsigned long long)guest_phys, slot);
	return 0;
}

int kvm_vcpu_get_regs(struct kvm_vcpu *vcpu, struct kvm_regs *regs)
{
	if (vcpu == NULL || vcpu->fd < 0 || regs == NULL)
		return -1;
	return kvm_ioctl(vcpu->fd, KVM_GET_REGS, regs, "KVM_GET_REGS");
}

int kvm_vcpu_set_regs(struct kvm_vcpu *vcpu, const struct kvm_regs *regs)
{
	if (vcpu == NULL || vcpu->fd < 0 || regs == NULL)
		return -1;
	return kvm_ioctl(vcpu->fd, KVM_SET_REGS, (void *)regs, "KVM_SET_REGS");
}

int kvm_vcpu_get_sregs(struct kvm_vcpu *vcpu, struct kvm_sregs *sregs)
{
	if (vcpu == NULL || vcpu->fd < 0 || sregs == NULL)
		return -1;
	return kvm_ioctl(vcpu->fd, KVM_GET_SREGS, sregs, "KVM_GET_SREGS");
}

int kvm_vcpu_set_sregs(struct kvm_vcpu *vcpu, const struct kvm_sregs *sregs)
{
	if (vcpu == NULL || vcpu->fd < 0 || sregs == NULL)
		return -1;
	return kvm_ioctl(vcpu->fd, KVM_SET_SREGS, (void *)sregs, "KVM_SET_SREGS");
}

int kvm_vcpu_run(struct kvm_vcpu *vcpu)
{
	if (vcpu == NULL || vcpu->fd < 0 || vcpu->run == NULL)
		return -1;
	return kvm_ioctl(vcpu->fd, KVM_RUN, NULL, "KVM_RUN");
}

/*
 * Decode an IDT gate for `vector`.
 *
 * Everything here is guest state, reached through the registered memory region
 * (kvm_userspace_mem_t + size) rather than through any VMM-side copy, which is
 * the only way to stay honest when the guest relocates its tables.
 */
int kvm_vcpu_idt_lookup(struct kvm_vcpu *vcpu, kvm_userspace_mem_t guest_base,
			uint64_t guest_base_size, unsigned vector,
			struct kvm_idt_entry *out)
{
	struct kvm_sregs sregs;
	const uint8_t *ram = guest_base;
	uint64_t entry_gpa, table_end;
	uint8_t d[16];
	int i, long_mode;

	if (vcpu == NULL || out == NULL || ram == NULL)
		return -1;

	memset(out, 0, sizeof(*out));

	if (kvm_vcpu_get_sregs(vcpu, &sregs) < 0)
		return -1;

	/* The IDT format depends on the mode: 8-byte legacy gates vs 16-byte
	 * 64-bit gates. Getting this wrong is not cosmetic -- it makes the VMM
	 * report a "present gate" that the CPU would never use. */
	long_mode = sregs.cs.l && (sregs.efer & 0x100);

	entry_gpa = (uint64_t)sregs.idt.base +
		    (uint64_t)vector * (long_mode ? 16u : 8u);
	table_end = (uint64_t)sregs.idt.base + sregs.idt.limit + 1;

	if (entry_gpa + (long_mode ? 16u : 8u) > table_end)
		return -1;

	if (entry_gpa + (long_mode ? 16u : 8u) < entry_gpa ||
	    entry_gpa + (long_mode ? 16u : 8u) > guest_base_size)
		return -1;

	for (i = 0; i < (long_mode ? 16 : 8); i++)
		d[i] = ram[entry_gpa + (uint64_t)i];

	out->selector = (uint16_t)(d[2] | (d[3] << 8));
	out->present = (d[5] & 0x80) != 0;
	out->dpl = (d[5] >> 5) & 3;
	out->type = d[5] & 0x0F;

	if (long_mode) {
		/* 64-bit gate:
		 *   d[0..1] offset 15:0   d[2..3] selector   d[4] IST
		 *   d[5]    type/attr     d[6..7] offset 31:16
		 *   d[8..11] offset 63:32 d[12..15] reserved
		 * Only the low 32 bits go into our 32-bit field; a real handler in
		 * our guests lives below 4 GiB, and truncating silently would be
		 * worse than reporting the low half and confirming present/type. */
		out->offset = (uint32_t)d[0] | ((uint32_t)d[1] << 8) |
			      ((uint32_t)d[6] << 16) | ((uint32_t)d[7] << 24);
		out->ist = d[4] & 0x7;
		out->offset_high = (uint32_t)d[8] | ((uint32_t)d[9] << 8) |
				   ((uint32_t)d[10] << 16) |
				   ((uint32_t)d[11] << 24);
	} else {
		/* legacy gate:
		 *   d[0..1] offset 15:0  d[2..3] selector  d[4] zero
		 *   d[5]    type/attr    d[6..7] offset 31:16 */
		out->offset = (uint32_t)d[0] | ((uint32_t)d[1] << 8) |
			      ((uint32_t)d[6] << 16) | ((uint32_t)d[7] << 24);
	}
	return 0;
}

/*
 * What mode is the vCPU executing in? Derived from the guest's own segment
 * state plus the mode-enable bits, exactly like the CPU decides it:
 *
 *   CS.L = 1 and EFER.LME = 1   -> 64-bit mode
 *   CS.D = 1, CS.L = 0          -> 32-bit protected mode
 *   CR0.PE = 0                  -> real mode
 *   otherwise                   -> 16-bit protected mode
 *
 * Diagnostic only: nothing in the VMM branches on this, it just turns "the guest
 * printed nothing" into "the guest never left 32-bit mode".
 */
const char *kvm_vcpu_mode_name(struct kvm_vcpu *vcpu)
{
	struct kvm_sregs s;

	if (vcpu == NULL || vcpu->fd < 0)
		return "unknown";
	if (kvm_vcpu_get_sregs(vcpu, &s) < 0)
		return "unknown";

	if (!(s.cr0 & 1))               /* CR0.PE */
		return "real mode";
	if (s.cs.l && (s.efer & 0x100)) /* CS.L + EFER.LME */
		return "64-bit long mode";
	if (s.cs.db)
		return "32-bit protected mode";
	return "16-bit protected mode";
}
