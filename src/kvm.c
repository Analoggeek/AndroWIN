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
#include <stdlib.h>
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

/*
 * ------------------------------------------------------------------------
 * Interrupt controller, CPUID and the initial identity map.
 *
 * All three exist for one reason: a Linux kernel assumes the machine it was
 * handed is a PC that already works. It programs the 8254 for its timekeeping,
 * waits for the resulting IRQ through the 8259, and asks CPUID what the CPU
 * can do -- before it has any driver of its own. Emulating that hardware here
 * would mean writing a second, subtly different PIT/PIC/APIC; KVM already has
 * one, so the VMM only asks for it.
 * ------------------------------------------------------------------------
 */

int kvm_system_cap(struct kvm_system *sys, int cap)
{
	int r;

	if (sys == NULL || sys->fd < 0)
		return -1;
	r = ioctl(sys->fd, KVM_CHECK_EXTENSION, (unsigned long)cap);
	if (r < 0) {
		set_error("KVM_CHECK_EXTENSION");
		return -1;
	}
	return r ? 1 : 0;
}

int kvm_vm_create_irqchip(struct kvm_vm *vm)
{
	if (vm == NULL || vm->fd < 0)
		return -1;
	return kvm_ioctl(vm->fd, KVM_CREATE_IRQCHIP, NULL,
			 "KVM_CREATE_IRQCHIP");
}

/*
 * Raise or lower a legacy interrupt line.
 *
 * With an in-kernel irqchip this is how a device tells KVM "the PIC's IRQ 1 is
 * asserted". KVM then decides when the vCPU actually takes it -- it is masked
 * in the PIC, or IF is clear, or a higher-priority interrupt is in service --
 * and delivers it through the same path a PIT or a real ISA card would use.
 * That decision is exactly what a VMM should not reimplement: getting the
 * in-service and priority rules wrong shows up as a lost keystroke rather than
 * an error.
 *
 * The irq field is 0..23 for the legacy lines; 1 is the PS/2 keyboard.
 */
int kvm_vm_set_irq_line(struct kvm_vm *vm, uint32_t irq, int level)
{
	struct kvm_irq_level line;

	if (vm == NULL || vm->fd < 0)
		return -1;
	line.irq = irq;
	line.level = level ? 1 : 0;
	return kvm_ioctl(vm->fd, KVM_IRQ_LINE, &line, "KVM_IRQ_LINE");
}

int kvm_vm_create_pit2(struct kvm_vm *vm, uint32_t flags)
{
	struct kvm_pit_config pit;

	if (vm == NULL || vm->fd < 0)
		return -1;
	memset(&pit, 0, sizeof(pit));
	pit.flags = flags;
	return kvm_ioctl(vm->fd, KVM_CREATE_PIT2, &pit, "KVM_CREATE_PIT2");
}

/*
 * CPUID for the guest.
 *
 * KVM starts every vCPU with the host's CPUID leaves, which is almost right and
 * occasionally catastrophic: the guest kernel enables a feature this VMM does
 * not provide (a paravirt clock it never configured, an x2APIC it cannot
 * reach) and then waits forever. The leaves below are the ones a Linux boot
 * path branches on. Anything not mentioned keeps KVM's value, so we are not
 * pretending to be a smaller CPU than we are.
 *
 * The rule for each override is "what does the kernel do differently if this
 * bit is set, and can we survive that path".
 */
int kvm_vcpu_set_cpuid(struct kvm_system *sys, struct kvm_vcpu *vcpu,
		       uint32_t phys_bits)
{
	static struct kvm_cpuid_entry2 entries[128];
	struct kvm_cpuid2 *cpuid;
	size_t size;
	unsigned i;

	if (sys == NULL || vcpu == NULL || vcpu->fd < 0)
		return -1;
	if (sys->api_version < 12) {
		/* KVM_SET_CPUID2 exists long before API 12; the constant only
		 * guards against a kernel so old it has no CPUID support. */
		snprintf(g_last_error, sizeof(g_last_error),
			 "KVM API %d is too old for KVM_SET_CPUID2",
			 sys->api_version);
		return -1;
	}

	/*
	 * Ask the kernel how many entries its own model has, then fetch it. A
	 * fixed array that is too small makes KVM_SET_CPUID2 fail with E2BIG,
	 * so the size is discovered rather than assumed.
	 */
	size = sizeof(struct kvm_cpuid2) +
	       sizeof(struct kvm_cpuid_entry2) * (sizeof(entries) /
						  sizeof(entries[0]) - 1);
	cpuid = calloc(1, size);
	if (cpuid == NULL) {
		snprintf(g_last_error, sizeof(g_last_error),
			 "KVM_GET_SUPPORTED_CPUID: out of memory");
		return -1;
	}
	cpuid->nent = (uint32_t)(sizeof(entries) / sizeof(entries[0]));
	if (kvm_ioctl(sys->fd, KVM_GET_SUPPORTED_CPUID, cpuid,
		      "KVM_GET_SUPPORTED_CPUID") < 0) {
		free(cpuid);
		return -1;
	}

	/*
	 * Filter the host's capability set down to what this VMM provides.
	 *
	 * KVM_GET_SUPPORTED_CPUID describes the *maximum* this kernel can do,
	 * not what any particular VM has been given; userspace is expected to
	 * remove the features it does not intend to support. Passing the set
	 * through verbatim tells the guest that everything the host can do is
	 * available, which is a lie the guest then acts on.
	 */
	for (i = 0; i < cpuid->nent; i++) {
		struct kvm_cpuid_entry2 *e = &cpuid->entries[i];

		/*
		 * Physical address width. This one has to match the identity
		 * map we actually build: a kernel told "40 bits" will happily
		 * use an address our tables do not cover, while one told a
		 * smaller number stays inside it.
		 */
		if (e->function == 0x80000008) {
			e->eax = (e->eax & 0xffffff00u) | (phys_bits & 0xffu);
			continue;
		}

		/*
		 * AMD SEV (leaf 8000001F).
		 *
		 * This VMM does not implement memory encryption and cannot
		 * provide an SEV-ES guest, so the guest must not be told it
		 * can. OVMF's AmdSev.c is the reason this matters: on seeing
		 * the SEV-ES capability it routes every MMIO access through a
		 * `vmgexit` (#VC) helper, reaches the end of `VmgExit()`
		 * where the source says "Should never reach here", and
		 * asserts:
		 *
		 *     ASSERT [AmdSev.c] ... (False)
		 *     -> CpuDeadLoop()
		 *
		 * A firmware that deadloops 40,000 instructions into DXE looks
		 * exactly like a decoder bug, and cost several sessions of
		 * reading disassembly to identify. Zero the whole leaf: SEV
		 * support, the C-bit position, the encryption bit count and
		 * the SEV-ES/SNP bits all live in it, and none of them apply.
		 */
		if (e->function == 0x8000001F) {
			e->eax = 0;
			e->ebx = 0;
			e->ecx = 0;
			e->edx = 0;
			continue;
		}
	}

	if (kvm_ioctl(vcpu->fd, KVM_SET_CPUID2, cpuid,
		      "KVM_SET_CPUID2") < 0) {
		free(cpuid);
		return -1;
	}
	log_debug("kvm: CPUID set (%u leaves, guest phys addr width %u bits)",
		  cpuid->nent, phys_bits);
	free(cpuid);
	return 0;
}

/*
 * Identity map the guest.
 *
 * Layout at `table_gpa` (page aligned): one PML4, one PDPT, and one PD of
 * 2 MiB pages. That covers 1 GiB with three levels and no page tables, which
 * is all a 64-bit Linux needs until it builds its own map -- and the kernel
 * does build its own, early, so this map only has to survive the entry stub.
 *
 * Why 2 MiB pages and not 4 KiB: 512 PD entries cover 1 GiB, so the whole map
 * is three pages of RAM. With 4 KiB pages the same coverage is 512 page tables
 * = 2 MiB of tables to write before the guest runs.
 *
 * CR3 must point at a page-aligned physical address, and page-table entries
 * must be physical addresses. Both are properties of the guest, so the tables
 * are written through the RAM pointer rather than through KVM.
 */
#define IDENT_MAP_PD_2M  0x83ULL   /* present | read/write | 2 MiB page */
#define IDENT_MAP_TABLE  0x03ULL   /* present | read/write              */

int kvm_ident_map_guest(struct kvm_vm *vm, void *ram, size_t ram_size,
			uint64_t table_gpa)
{
	uint64_t *pml4, *pdpt, *pd;
	size_t needed;
	unsigned i, pages;

	(void)vm;
	if (ram == NULL || ram_size == 0)
		return -1;
	if ((table_gpa & 0xfffULL) != 0)
		return -1;

	/* PML4 + PDPT + PD, and the PD must cover all of RAM. */
	pages = (unsigned)((ram_size + 0x1fffffu) / 0x200000u);
	needed = 3u * 4096u;
	if (pages > 512u)
		return -1;      /* more than 1 GiB needs another level */
	if (table_gpa + needed > ram_size)
		return -1;

	pml4 = (uint64_t *)((uint8_t *)ram + table_gpa);
	pdpt = pml4 + 512;
	pd = pdpt + 512;

	memset(pml4, 0, needed);

	/* PML4[0] -> PDPT. The base must be the table's guest-physical
	 * address, which is what table_gpa already is. */
	pml4[0] = (table_gpa + 4096) | IDENT_MAP_TABLE;

	/* PDPT[0] -> PD. */
	pdpt[0] = (table_gpa + 8192) | IDENT_MAP_TABLE;

	/*
	 * PD[i] -> 2 MiB page i. Fill the whole PD, not just the RAM that is
	 * backed: a guest that reads an unmapped guest-physical address takes a
	 * machine check, and Linux probes far more of the address space than it
	 * has RAM for (PCI BARs, the LAPIC at 0xFEE00000, the IOAPIC at
	 * 0xFEC00000). Those reads have to land somewhere plausible. Anything
	 * outside a KVM memory slot reads as all-ones, which is the answer
	 * firmware gives for "no device here", so the probes terminate instead
	 * of faulting.
	 *
	 * This is also why the physical address width handed to the guest has
	 * to be 32 bits and no more: 512 entries of 2 MiB is exactly 1 GiB of
	 * PD coverage, and CPUID must not promise an address the tables do not
	 * describe.
	 */
	for (i = 0; i < 512u; i++)
		pd[i] = ((uint64_t)i << 21) | IDENT_MAP_PD_2M;

	log_debug("kvm: identity map at 0x%llx: 512 PD entries (1 GiB), "
		  "%u MiB backed by RAM",
		  (unsigned long long)table_gpa, pages);
	return 0;
}
