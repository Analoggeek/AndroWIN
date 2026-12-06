/*
 * vm.c - VM lifecycle, guest memory, real-mode entry state and the run loop.
 *
 * This file owns policy; kvm.c owns ioctls. Anything KVM-specific is a call
 * into kvm.c so the run loop reads like a state machine instead of a pile of
 * ioctl error checks.
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "bootimage.h"
#include "bootinfo_build.h"
#include "log.h"
#include "pci.h"
#include <stdlib.h>

#include "hostinput.h"
#include "vm.h"

/*
 * Log level for per-exit lines (I/O port traffic). A normal run stays quiet so
 * the only thing on stdout/stderr is the guest's own output; -vv turns each
 * I/O exit into one debug line. Default is TRACE, i.e. above the default INFO
 * threshold and therefore invisible.
 */
static int pio_trace_level(const struct vm *vm)
{
	return vm->io_log_level;
}

/*
 * Guest time. Kept in one pointer rather than handed to every handler: the clock
 * is a property of the running VM, exactly like the RAM pointer, and a device that
 * had to be passed one more context argument to ask "how long has the guest been
 * running" would be a device that is harder to write for no gain.
 *
 * Only one VM runs per process, and vm_init() is where that stops being an
 * assumption: it publishes itself here.
 */
static struct vm *g_running_vm;

uint64_t vm_clock_ns(void)
{
	return g_running_vm != NULL ? g_running_vm->clock_ns : 0;
}

void vm_clock_advance(struct vm *vm, uint64_t ns)
{
	if (vm != NULL)
		vm->clock_ns += ns;
}

int vm_init(struct vm *vm)
{
	if (vm == NULL)
		return -1;

	memset(vm, 0, sizeof(*vm));
	g_running_vm = vm;
	vm->kvm.fd = -1;
	vm->kvmvm.fd = -1;
	vm->vcpu.fd = -1;
	vm->io_log_level = LOG_TRACE;

	if (kvm_system_open(&vm->kvm) < 0) {
		log_error("%s", kvm_last_error());
		return -1;
	}
	if (kvm_vm_create(&vm->kvm, &vm->kvmvm) < 0) {
		log_error("%s", kvm_last_error());
		vm_destroy(vm);
		return -1;
	}
	/*
	 * The in-kernel irqchip, here and not later, because the kernel refuses
	 * KVM_CREATE_IRQCHIP once any vCPU exists (-EINVAL, and it used not to
	 * check at all -- older kernels accepted it and silently gave the vCPU
	 * no local APIC). It has to be the first thing that happens to the VM
	 * after it is created.
	 *
	 * This ordering is not a preference. KVM_CREATE_VCPU installs a private
	 * memory slot for the local APIC at 0xFEE00000 when an in-kernel irqchip
	 * is present, and that only happens if the irqchip already exists: the
	 * two orders are 40 lines apart in this file and only one of them boots.
	 *
	 * The PIT comes after the vCPU, because KVM_CREATE_PIT2 ties the 8254 to
	 * the vCPU's irqchip and refuses to run without one.
	 */
	if (vm_create_irqchip(vm) < 0) {
		vm_destroy(vm);
		return -1;
	}
	if (kvm_vm_create_vcpu(&vm->kvmvm, 0, &vm->vcpu) < 0) {
		log_error("%s", kvm_last_error());
		vm_destroy(vm);
		return -1;
	}
	/*
	 * The run page must be mapped before memory regions are registered:
	 * KVM needs it to hand the region table to the vCPU.
	 */
	if (kvm_vcpu_run_map(&vm->vcpu) < 0) {
		log_error("%s", kvm_last_error());
		vm_destroy(vm);
		return -1;
	}
	return 0;
}

int vm_create_irqchip(struct vm *vm)
{
	if (vm == NULL)
		return -1;
	if (vm->irqchip)
		return 0;

	/*
	 * The capability probe is separate from the ioctl on purpose: without
	 * KVM_CAP_IRQCHIP the ioctl returns ENOTTY, which says nothing about
	 * *what* is missing. A firmware boot that hangs with no log at all is
	 * exactly the symptom of a missing PIC, so the failure has to name it.
	 */
	if (kvm_system_cap(&vm->kvm, KVM_CAP_IRQCHIP) != 1) {
		log_error("this KVM has no in-kernel irqchip (KVM_CAP_IRQCHIP): "
			  "firmware and Linux both need a PIC");
		return -1;
	}
	if (kvm_vm_create_irqchip(&vm->kvmvm) < 0) {
		log_error("%s", kvm_last_error());
		/* Name the ordering rule, because EINVAL here is the one
		 * error whose cause is not visible from this line. */
		if (errno == EINVAL)
			log_error("KVM_CREATE_IRQCHIP was refused -- it must be "
				  "issued before any vCPU exists");
		return -1;
	}
	vm->irqchip_pic = 1;
	if (kvm_system_cap(&vm->kvm, KVM_CAP_PIT2) != 1) {
		log_error("this KVM has no KVM_CREATE_PIT2: firmware measures its "
			  "clock with the 8254, and Linux keeps time with it");
		return -1;
	}
	if (kvm_vm_create_pit2(&vm->kvmvm, 0) < 0) {
		log_error("%s", kvm_last_error());
		return -1;
	}
	vm->irqchip = 1;
	/*
	 * Say where they are, because a guest that cannot reach them says
	 * nothing useful: it writes to 0xFEC00000, gets a machine check, and
	 * the log shows a fault with no address attached.
	 */
	log_info("irqchip: in-kernel 8259 pair, IOAPIC at 0xFEC00000, LAPIC at "
		 "0xFEE00000, 8254 PIT");
	return 0;
}

int vm_has_irqchip(const struct vm *vm)
{
	return vm != NULL && vm->irqchip;
}

void vm_destroy(struct vm *vm)
{
	int i;

	if (vm == NULL)
		return;

	for (i = vm->ndevs - 1; i >= 0; i--) {
		if (vm->devs[i] != NULL && vm->devs[i]->destroy != NULL)
			vm->devs[i]->destroy(vm, vm->dev_data[i]);
	}
	vm->ndevs = 0;

	/* No VM is running after this: a device that asks the clock would
	 * otherwise read a counter belonging to a torn-down machine. */
	if (g_running_vm == vm)
		g_running_vm = NULL;

	if (vm->ram != NULL) {
		munmap(vm->ram, vm->ram_size);
		vm->ram = NULL;
	}
	kvm_vcpu_close(&vm->vcpu);
	kvm_vm_close(&vm->kvmvm);
	kvm_system_close(&vm->kvm);
}

int vm_add_device(struct vm *vm, const struct device_ops *ops, void *data)
{
	if (vm == NULL || ops == NULL)
		return -1;
	if (vm->ndevs >= VM_MAX_DEVICES) {
		log_error("too many devices (max %d)", VM_MAX_DEVICES);
		return -1;
	}
	if (ops->init != NULL && ops->init(vm, data) < 0) {
		log_error("device %s failed to init",
			  ops->name ? ops->name : "?");
		return -1;
	}
	vm->devs[vm->ndevs] = (struct device_ops *)ops;
	vm->dev_data[vm->ndevs] = data;
	vm->ndevs++;
	if (ops->mmio_size != 0 && ops->mmio_base != 0)
		log_debug("vm: device %s MMIO 0x%llx..0x%llx", ops->name,
			  (unsigned long long)ops->mmio_base,
			  (unsigned long long)(ops->mmio_base + ops->mmio_size));
	else
		log_debug("vm: device %s registered", ops->name ? ops->name : "?");
	return 0;
}

static size_t page_size(void)
{
	long page = sysconf(_SC_PAGESIZE);

	return page > 0 ? (size_t)page : 4096u;
}

int vm_set_ram_size(struct vm *vm, uint64_t bytes)
{
	size_t page;

	if (vm == NULL)
		return -1;
	page = page_size();
	/* Round up rather than reject: a caller asking for 128 MiB means "at
	 * least 128 MiB", and every consumer below reads vm->ram_size. */
	vm->ram_size = (size_t)((bytes + page - 1) & ~(uint64_t)(page - 1));
	return vm->ram_size > 0 ? 0 : -1;
}

int vm_allocate_ram(struct vm *vm)
{
	if (vm == NULL)
		return -1;

	/* vm_set_ram_size() may have chosen a size; otherwise default. */
	if (vm->ram_size == 0)
		if (vm_set_ram_size(vm, VM_RAM_SIZE) < 0)
			return -1;

	vm->ram = mmap(NULL, vm->ram_size, PROT_READ | PROT_WRITE,
		       MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
	if (vm->ram == MAP_FAILED) {
		vm->ram = NULL;
		log_error("mmap guest RAM (%zu bytes): %s", vm->ram_size,
			  strerror(errno));
		return -1;
	}
	memset(vm->ram, 0, vm->ram_size);

	if (kvm_vm_set_memory(&vm->kvmvm, 0, VM_GUEST_BASE,
			      (kvm_userspace_mem_t)vm->ram,
			      (uint64_t)vm->ram_size, 0) < 0) {
		log_error("%s", kvm_last_error());
		munmap(vm->ram, vm->ram_size);
		vm->ram = NULL;
		return -1;
	}

	/*
	 * RAM above 4 GiB, always present.
	 *
	 * A PC with 4 GiB of usable RAM has it split, because the firmware ROM,
	 * the MMIO apertures and the PCI windows occupy the top of the 32-bit
	 * address space. OVMF's DXE core is relocated above 4 GiB during PEI,
	 * so a machine without memory there executes zeroes and takes a triple
	 * fault -- which is exactly what happened before this window existed
	 * (a fetch at 0x10090fef2, sixteen bytes into a region nobody had
	 * registered).
	 *
	 * It is allocated even when the guest is not a firmware image: the cost
	 * is one anonymous mapping that is never touched, and making it
	 * conditional is how "it works on my machine" gets into a VMM.
	 */
	vm->high_ram = mmap(NULL, VM_HIGH_RAM_SIZE, PROT_READ | PROT_WRITE,
			    MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
	if (vm->high_ram == MAP_FAILED) {
		vm->high_ram = NULL;
		log_error("mmap high RAM (%u bytes): %s", VM_HIGH_RAM_SIZE,
			  strerror(errno));
		munmap(vm->ram, vm->ram_size);
		vm->ram = NULL;
		return -1;
	}
	memset(vm->high_ram, 0, VM_HIGH_RAM_SIZE);
	if (kvm_vm_set_memory(&vm->kvmvm, VM_HIGH_RAM_SLOT, 0x100000000ull,
			      (kvm_userspace_mem_t)vm->high_ram,
			      (uint64_t)VM_HIGH_RAM_SIZE, 0) < 0) {
		log_error("%s", kvm_last_error());
		munmap(vm->high_ram, VM_HIGH_RAM_SIZE);
		vm->high_ram = NULL;
		return -1;
	}
	log_info("vm: high RAM %u MiB at 0x100000000", VM_HIGH_RAM_SIZE / (1024 * 1024));
	return 0;
}

/*
 * Publish the memory map for the guest.
 *
 * Called after RAM is registered and before the guest runs, because the guest
 * may read the map on its very first instruction after reaching long mode. The
 * log line comes from the same map that gets written, so the acceptance test
 * cannot pass while the guest actually received something different.
 */
int vm_build_bootinfo(struct vm *vm, uint32_t image_bytes)
{
	struct e820_map map;
	unsigned i;

	if (vm == NULL || vm->ram == NULL)
		return -1;

	memset(&map, 0, sizeof(map));
	e820_set_image(&map, image_bytes);
	e820_build(&map, (uint64_t)vm->ram_size);

	if (e820_write(&map, vm->ram, vm->ram_size) < 0)
		return -1;

	log_info("bootinfo: E820 map at 0x%x (%u entries, %llu KiB usable)",
		 BOOTINFO_GPA, map.count,
		 (unsigned long long)(map.usable_bytes / 1024));

	for (i = 0; i < map.count; i++)
		log_debug("bootinfo:   [%u] %-14s 0x%010llx len 0x%09llx type %u",
			  i, map.entries[i].name,
			  (unsigned long long)map.entries[i].base,
			  (unsigned long long)map.entries[i].len,
			  map.entries[i].type);

	if (map.image_bytes != 0)
		log_info("bootinfo: boot image at 0x%llx (%u bytes, %u sectors)",
			 (unsigned long long)map.image_gpa, map.image_bytes,
			 map.image_sectors);

	return 0;
}

int vm_stage_boot_image(struct vm *vm, const void *data, size_t len)
{
	if (vm == NULL || vm->ram == NULL || data == NULL)
		return -1;

	/* Placement is a policy decision from bootinfo.h, not a caller's choice:
	 * the MBR finds the image through the header, so the two cannot diverge.
	 * This staged copy is the milestone-6 fallback path; since milestone 7 the
	 * MBR reads those same bytes from the virtio disk instead. */
	if (vm_load_image(vm, data, len, BOOT_IMAGE_GPA) < 0)
		return -1;

	log_info("disk: staged %zu-byte boot image at GPA 0x%x (sectors 0..%u)",
		 len, BOOT_IMAGE_GPA, bootimage_last_sector(len));
	return 0;
}

int vm_load_image(struct vm *vm, const void *data, size_t len,
		  uint64_t guest_phys)
{
	if (vm == NULL || vm->ram == NULL || data == NULL)
		return -1;

	/* Reject rather than truncate: a short image means a broken build and
	 * silently running half a guest is worse than failing loudly. */
	/* RAM starts at guest phys 0, so only the upper bound can be violated.
	 * Subtraction (not addition) keeps this immune to uint64 overflow. */
	if (len > vm->ram_size ||
	    guest_phys > (uint64_t)vm->ram_size - len) {
		log_error("image (%zu bytes at 0x%llx) does not fit guest RAM "
			  "(0x%llx..0x%llx)", len,
			  (unsigned long long)guest_phys,
			  (unsigned long long)VM_GUEST_BASE,
			  (unsigned long long)(VM_GUEST_BASE + vm->ram_size));
		return -1;
	}

	memcpy((uint8_t *)vm->ram + (guest_phys - VM_GUEST_BASE), data, len);
	log_info("loaded %zu bytes of guest image at 0x%llx", len,
		 (unsigned long long)guest_phys);
	return 0;
}

/*
 * Fill one descriptor cache for real mode: base 0, 4 GiB-ish limit expressed in
 * bytes (0xFFFF with G=0), present, DPL 0, 16-bit, expand-up.
 */
static void vm_set_seg(struct kvm_segment *s, uint16_t selector, uint8_t type)
{
	s->selector = selector;
	s->base = 0;
	s->limit = 0xFFFF;
	s->type = type;
	s->present = 1;
	s->dpl = 0;
	s->db = 0;   /* 16-bit */
	s->s = 1;    /* code/data, not system */
	s->l = 0;    /* not long mode */
	s->g = 0;    /* byte granularity */
	s->avl = 0;
	s->unusable = 0;
}

/*
 * Long-mode (64-bit) entry state, for the Linux boot protocol.
 *
 * Linux's 64-bit entry contract (Documentation/arch/x86/boot.rst, "64-bit Boot
 * Protocol") is short and unforgiving:
 *
 *   - CPU in 64-bit mode with paging enabled and an identity map covering the
 *     kernel, the zero page and the command line
 *   - a GDT with __BOOT_CS = 0x10 (4 GiB flat, execute/read, L=1) and
 *     __BOOT_DS = 0x18 (4 GiB flat, read/write)
 *   - CS = 0x10, DS = ES = SS = 0x18, interrupts disabled
 *   - %rsi = physical address of struct boot_params
 *   - %rbp = %rdi = %rbx = 0
 *
 * The GDT is the subtle part: KVM wants every segment register to have a
 * descriptor behind it, so the six descriptors live in guest RAM at
 * `gdt_gpa` and GDTR points there. The segment *caches* are then set up to
 * match, because that is what the CPU actually uses until the kernel reloads
 * them -- and Linux reads them before it does.
 *
 * No IDT: the kernel installs its own before it can take a fault, and until
 * then an interrupt would be fatal anyway (interrupts are disabled, and there
 * is nothing that can raise a fault we could survive here).
 */
static void vm_set_long_seg(struct kvm_segment *s, uint16_t selector,
			    uint64_t base, uint32_t limit, uint8_t type,
			    int code)
{
	s->selector = selector;
	s->base = base;
	s->limit = limit;
	s->type = type;
	s->present = 1;
	s->dpl = 0;
	s->db = 0;      /* 64-bit code uses L, data segments ignore D */
	s->s = 1;
	s->l = code ? 1 : 0;
	s->g = 1;       /* 4 KiB granularity: limit 0xFFFFF = 4 GiB */
	s->avl = 0;
	s->unusable = 0;
}

int vm_setup_long_mode(struct vm *vm, uint64_t rip, uint64_t boot_params_gpa,
		       uint64_t page_table_gpa, uint64_t gdt_gpa)
{
	struct kvm_sregs sregs;
	struct kvm_regs regs;
	uint64_t *gdt;
	unsigned i;

	if (vm == NULL || vm->ram == NULL)
		return -1;
	if (gdt_gpa + 8 * 3 > vm->ram_size)
		return -1;

	/*
	 * The GDT itself. Entry 0 is the null descriptor the CPU requires;
	 * 0x10 is the code segment (P=1, DPL=0, S=1, type 0xA execute/read,
	 * L=1, G=1, limit 0xFFFFF) and 0x18 the data segment (type 0x2). The
	 * encodings are spelled out rather than built from a helper because
	 * these two values are quoted in the boot protocol and a wrong bit here
	 * is a triple fault with no message.
	 */
	gdt = (uint64_t *)((uint8_t *)vm->ram + gdt_gpa);
	for (i = 0; i < 3; i++)
		gdt[i] = 0;
	gdt[1] = 0x00AF9A000000FFFFULL;  /* 0x10: code, L=1, DPL=0, 4 GiB */
	gdt[2] = 0x00CF92000000FFFFULL;  /* 0x18: data, DPL=0, 4 GiB       */

	if (kvm_vcpu_get_sregs(&vm->vcpu, &sregs) < 0) {
		log_error("%s", kvm_last_error());
		return -1;
	}

	sregs.cs = (struct kvm_segment){ 0 };
	sregs.ds = (struct kvm_segment){ 0 };
	sregs.es = (struct kvm_segment){ 0 };
	sregs.fs = (struct kvm_segment){ 0 };
	sregs.gs = (struct kvm_segment){ 0 };
	sregs.ss = (struct kvm_segment){ 0 };
	sregs.tr = (struct kvm_segment){ 0 };
	sregs.ldt = (struct kvm_segment){ 0 };
	sregs.tr.unusable = 1;
	sregs.ldt.unusable = 1;
	/* A long-mode segment with an empty selector must be marked unusable,
	 * not merely limit 0: KVM rejects a "present" descriptor with selector
	 * 0 and the guest would fault on the first FS/GS access. */
	sregs.fs.unusable = 1;
	sregs.gs.unusable = 1;

	vm_set_long_seg(&sregs.cs, 0x10, 0, 0xFFFFF, 0xA, 1);
	vm_set_long_seg(&sregs.ds, 0x18, 0, 0xFFFFF, 0x2, 0);
	vm_set_long_seg(&sregs.es, 0x18, 0, 0xFFFFF, 0x2, 0);
	vm_set_long_seg(&sregs.ss, 0x18, 0, 0xFFFFF, 0x2, 0);
	sregs.fs = sregs.ds;
	sregs.gs = sregs.ds;

	sregs.gdt.base = gdt_gpa;
	sregs.gdt.limit = 8 * 3 - 1;

	sregs.idt.base = 0;
	sregs.idt.limit = 0;

	/*
	 * Paging and long mode. CR0.PG must be set *with* EFER.LME and CR4.PAE
	 * already in place: setting PG alone gives a 32-bit page walk, setting
	 * LME alone does nothing. This is the same order our own lm.bin guest
	 * uses, and the order the architecture requires.
	 *
	 * EFER.SCE (syscall enable) and EFER.NXE are left at 0: Linux enables
	 * NX itself once it has its own page tables, and a SYSCALL before that
	 * would land in a kernel that has not set STAR/LSTAR.
	 */
	sregs.cr3 = page_table_gpa;
	sregs.cr4 = 0x20;               /* CR4.PAE */
	sregs.cr0 = 0x80000001ULL;      /* CR0.PG | CR0.PE */
	sregs.efer = 0x100;             /* EFER.LME */
	if (kvm_vcpu_set_sregs(&vm->vcpu, &sregs) < 0) {
		log_error("%s", kvm_last_error());
		return -1;
	}

	memset(&regs, 0, sizeof(regs));
	regs.rflags = 0x2;              /* interrupts disabled, reserved bit */
	regs.rip = rip;
	regs.rsp = (uint64_t)vm->ram_size;   /* a stack the kernel can use early */
	/*
	 * The handoff registers. %rsi is the only one the protocol requires;
	 * the other two are explicitly required to be zero, and a kernel that
	 * finds junk there takes a different boot path (they are inherited from
	 * the real-mode stub's calling convention).
	 */
	regs.rsi = boot_params_gpa;
	regs.rbp = 0;
	regs.rdi = 0;
	regs.rbx = 0;
	if (kvm_vcpu_set_regs(&vm->vcpu, &regs) < 0) {
		log_error("%s", kvm_last_error());
		return -1;
	}

	log_debug("vm: vCPU entering Linux at 0x%llx in 64-bit mode, "
		  "boot_params=0x%llx cr3=0x%llx",
		  (unsigned long long)rip,
		  (unsigned long long)boot_params_gpa,
		  (unsigned long long)page_table_gpa);
	return 0;
}

/* ================================================== firmware ROM window */

struct kvm_vm *vm_kvm(struct vm *vm)
{
	return vm == NULL ? NULL : &vm->kvmvm;
}

int vm_map_mmio_window(struct vm *vm, uint64_t guest_phys, uint64_t size,
		       const char *name)
{
	struct mmio_window *w;  /* the struct lives in struct vm */
	void *host;
	unsigned slot;

	if (vm == NULL || size == 0)
		return -1;
	if (guest_phys & 0xFFF || size & 0xFFF) {
		log_error("vm: MMIO window %s at 0x%llx+0x%llx is not "
			  "page-aligned", name != NULL ? name : "?",
			  (unsigned long long)guest_phys,
			  (unsigned long long)size);
		return -1;
	}
	if (vm->n_mmio_windows >= VM_MAX_MMIO_WINDOWS) {
		log_error("vm: too many MMIO windows (max %d), %s not mapped",
			  VM_MAX_MMIO_WINDOWS, name != NULL ? name : "?");
		return -1;
	}
	host = mmap(NULL, (size_t)size, PROT_READ | PROT_WRITE,
		    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (host == MAP_FAILED) {
		log_error("vm: mmap %llu KiB for %s: %s",
			  (unsigned long long)(size / 1024),
			  name != NULL ? name : "?",
			  strerror(errno));
		return -1;
	}
	slot = VM_MMIO_SLOT_MIN + (unsigned)vm->n_mmio_windows;
	if (kvm_vm_set_memory(&vm->kvmvm, slot, guest_phys,
			      (kvm_userspace_mem_t)host, size, 0) < 0) {
		log_error("%s", kvm_last_error());
		munmap(host, (size_t)size);
		return -1;
	}
	w = &vm->mmio_windows[vm->n_mmio_windows++];
	w->host = host;
	w->gpa = guest_phys;
	w->size = size;
	w->slot = slot;
	if (name != NULL) {
		snprintf(w->name, sizeof(w->name), "%s", name);
	} else {
		w->name[0] = '\0';
	}
	log_debug("kvm: MMIO window %s at 0x%llx+0x%llx (slot %u)",
		  w->name, (unsigned long long)guest_phys,
		  (unsigned long long)size, slot);
	return 0;
}

uint64_t vm_install_flat_gdt(struct vm *vm, uint64_t gpa)
{
	uint64_t *gdt;

	if (vm == NULL || vm->ram == NULL || gpa + 8 * 3 > vm->ram_size)
		return 0;
	gdt = (uint64_t *)((uint8_t *)vm->ram + gpa);
	gdt[0] = 0;
	/*
	 * 0x08 is a 16-bit code segment, not a long-mode one.
	 *
	 * vm_setup_long_mode()'s GDT has 0x08 as L=1 because a kernel entry needs
	 * it. At reset the guest is in real mode and the first thing firmware
	 * does is a far jump to relocate itself; if 0x08 says L=1 the CPU loads
	 * it as a 64-bit code segment and the jump is a #GP before a single byte
	 * of firmware code has run. D=0 (16-bit) with a 4 GiB limit is the
	 * segment firmware actually uses, and it can load its own GDT the moment
	 * it wants something else.
	 */
	gdt[1] = 0x008F9A000000FFFFULL;  /* 0x08: 16-bit code, DPL=0, 4 GiB */
	gdt[2] = 0x008F92000000FFFFULL;  /* 0x10: 16-bit data, DPL=0, 4 GiB */
	return gpa;
}

/*
 * The state a real CPU is in immediately after RESET#, as far as a guest can
 * observe.
 *
 * This is NOT vm_setup_real_mode(). That function models "a bootloader was
 * loaded at 0000:7C00 and jumped to", so its segments are flat and zero-based.
 * Firmware is entered the other way round: CS.base is 0xFFFF0000 and the alias
 * F000:FFF0 is how the instruction at linear 0xFFFFFFF0 becomes reachable
 * before any segment register has been loaded. Using the bootloader state here
 * fetches the first instruction from 0x0000FFF0 -- i.e. from RAM -- and the
 * guest then executes zeroes while reporting nothing wrong.
 */
int vm_setup_reset_state(struct vm *vm)
{
	struct kvm_sregs sregs;
	struct kvm_regs regs;
	uint64_t gdt_gpa;

	if (vm == NULL || vm->ram == NULL)
		return -1;

	/*
	 * The GDT goes at 0x7000 rather than at 0: address 0 is where a null
	 * dereference lands, and a descriptor table there turns a real fault
	 * into a plausible-looking "wrote to 0x0".
	 */
	gdt_gpa = vm_install_flat_gdt(vm, 0x7000);
	if (gdt_gpa == 0) {
		log_error("vm: could not place the reset GDT");
		return -1;
	}

	if (kvm_vcpu_get_sregs(&vm->vcpu, &sregs) < 0) {
		log_error("%s", kvm_last_error());
		return -1;
	}

	/*
	 * CS is the segment that makes 0xFFFFFFF0 reachable: base 0xFFFF0000,
	 * limit 0xFFFF, 16-bit. SS keeps a zero base so that a PUSH in this
	 * mode writes to RAM and not into the firmware image.
	 */
	memset(&sregs.cs, 0, sizeof(sregs.cs));
	sregs.cs.selector = 0xF000;
	sregs.cs.base = 0xFFFF0000ull;
	sregs.cs.limit = 0xFFFF;
	sregs.cs.type = 0xB;            /* code, accessed, read */
	sregs.cs.present = 1;
	sregs.cs.s = 1;
	sregs.cs.db = 0;
	sregs.cs.g = 0;

	vm_set_seg(&sregs.ds, 0x0000, 0x3);
	vm_set_seg(&sregs.es, 0x0000, 0x3);
	vm_set_seg(&sregs.ss, 0x0000, 0x3);
	vm_set_seg(&sregs.fs, 0x0000, 0x3);
	vm_set_seg(&sregs.gs, 0x0000, 0x3);

	sregs.tr = (struct kvm_segment){ 0 };
	sregs.ldt = (struct kvm_segment){ 0 };
	sregs.tr.unusable = 1;
	sregs.ldt.unusable = 1;

	/*
	 * CR0 = 0x60000010 exactly: CD (bit 30), NW (bit 29) and ET (bit 4)
	 * set, PE clear so the CPU is in real mode, PG clear so there is no
	 * paging. KVM derives the guest's mode from these bits; PE or PG here
	 * would make the very first instruction fetch a #GP.
	 */
	sregs.cr0 = 0x60000010ull;
	sregs.cr3 = 0;
	sregs.cr4 = 0;
	sregs.efer = 0;

	/*
	 * GDTR and IDTR keep their reset values: a base above the 4 GiB range
	 * with a limit small enough that any load faults. A real machine
	 * resets with GDTR.base = 0xFFFF0000, which is not a valid table -- so
	 * instead of reproducing a value no guest can use, a real flat GDT is
	 * installed and the guest is free to overwrite it.
	 */
	sregs.gdt.base = gdt_gpa;
	sregs.gdt.limit = 8 * 3 - 1;
	sregs.idt.base = 0;
	sregs.idt.limit = 0xFFFF;

	if (kvm_vcpu_set_sregs(&vm->vcpu, &sregs) < 0) {
		log_error("%s", kvm_last_error());
		return -1;
	}

	memset(&regs, 0, sizeof(regs));
	regs.rflags = 0x2;
	regs.rip = 0xFFF0;              /* CS:IP F000:FFF0 -> linear 0xFFFFFFF0 */
	regs.rsp = 0;                   /* firmware builds its own stack */
	if (kvm_vcpu_set_regs(&vm->vcpu, &regs) < 0) {
		log_error("%s", kvm_last_error());
		return -1;
	}

	log_debug("vm: vCPU at architectural reset, CS:IP=F000:FFF0 "
		  "(linear 0xFFFFFFF0), CR0=0x%llx",
		  (unsigned long long)sregs.cr0);
	return 0;
}

/*
 * Real-mode entry state.
 *
 * Real mode means CR0.PE = 0, and the segment descriptor caches are flat:
 * base 0, limit 0xFFFF, present, 16-bit. KVM keeps the caches in kvm_sregs;
 * we do not need GDT/LDT entries as long as we stay in real mode.
 *
 * RFLAGS = 0x2 (reserved bit 1). EFER.LME must be 0, and for a clean real-mode
 * start SYSENTER/STAR are irrelevant. RAX..R15 are zeroed so the guest starts
 * from a known state, not from whatever the host left in the vCPU.
 */
int vm_setup_real_mode(struct vm *vm, uint16_t cs, uint16_t ip)
{
	struct kvm_sregs sregs;
	struct kvm_regs regs;

	if (vm == NULL)
		return -1;

	if (kvm_vcpu_get_sregs(&vm->vcpu, &sregs) < 0) {
		log_error("%s", kvm_last_error());
		return -1;
	}

	/* 16-bit real-mode code and data segments: base 0, 64 KiB limit. */
	vm_set_seg(&sregs.es, 0x0000, 0x3);   /* data */
	vm_set_seg(&sregs.cs, cs,     0xB);   /* code, read/accessed */
	vm_set_seg(&sregs.ss, 0x0000, 0x3);
	vm_set_seg(&sregs.ds, 0x0000, 0x3);
	vm_set_seg(&sregs.fs, 0x0000, 0x3);
	vm_set_seg(&sregs.gs, 0x0000, 0x3);

	/* Real mode: protection off. PAE/PSE/paging off too. */
	sregs.cr0 &= ~0x80000001ULL; /* clear PE(0) and PG(31) */
	sregs.cr3 = 0;
	sregs.cr4 = 0;
	sregs.efer = 0;

	if (kvm_vcpu_set_sregs(&vm->vcpu, &sregs) < 0) {
		log_error("%s", kvm_last_error());
		return -1;
	}

	memset(&regs, 0, sizeof(regs));
	regs.rflags = 0x2;
	regs.rip = ip;
	/*
	 * A real-mode guest needs a stack before it can CALL anything, and a
	 * bootloader's output routine is a subroutine precisely because it is
	 * called from everywhere. Leaving RSP at 0 meant the first PUSH wrote to
	 * 0xFFFFFFFC, which is outside RAM: the shim reported "unsupported
	 * opcode 0x00 at 0" and real KVM would have raised #PF.
	 *
	 * 0x7C00 is where a BIOS stands the stack on a real boot: it grows down
	 * away from the MBR entry point, so the sector the guest is executing
	 * from is never written over.
	 */
	regs.rsp = 0x7C00;
	/* BIOS/EDD convention for an MBR entry: AX = 0xAA55 means "you were
	 * loaded as a boot sector", EBX = destination of the drive access. Our
	 * payloads ignore both; a real boot sector can check AX. */
	regs.rax = 0xAA55;
	regs.rbx = BOOT_IMAGE_GPA;
	/* kvm_regs has no CS; it lives in sregs (set above). */
	if (kvm_vcpu_set_regs(&vm->vcpu, &regs) < 0) {
		log_error("%s", kvm_last_error());
		return -1;
	}

	log_debug("vm: vCPU in real mode CS:IP=%04x:%04x, RFLAGS=0x%llx",
		  cs, ip, (unsigned long long)regs.rflags);
	return 0;
}

/* Dispatch a guest I/O port access to the registered devices. */
/*
 * One line per unhandled exit, with the exact address and size.
 *
 * A firmware boot does not fail at the first unknown device: it probes, gets
 * 0xFF back from a read or silently drops a write, and then hangs somewhere
 * unrelated twenty thousand instructions later. The exit that revealed the gap
 * is the only useful evidence, so it is printed at *warning* level rather than
 * trace -- a log that has to be re-run at higher verbosity to contain the one
 * line that matters is a log that was not much use the first time.
 *
 * These are also counted, so the end of a run can say "17 unhandled exits" and a
 * test can assert zero rather than grepping for the absence of a warning.
 */
static void note_unhandled_pio(struct vm *vm, uint16_t port, int size, int in)
{
	if (in)
		log_warn("unhandled I/O in port=0x%03x size=%d", port, size);
	else
		log_warn("unhandled I/O out port=0x%03x size=%d", port, size);
	vm->unhandled_io++;
}

static int handle_pio(struct vm *vm, const struct kvm_run *run)
{
	/* kvm_run's io member is an anonymous struct, so keep a pointer to it
	 * rather than naming a type. */
	const __typeof__(run->io) *io = &run->io;
	uint8_t *data = (uint8_t *)run + run->io.data_offset;
	int i, handled = 0;

	log_msg(pio_trace_level(vm),
		"exit %d: IO %s port=0x%03x size=%d",
		run->exit_reason, io->direction == KVM_EXIT_IO_IN ? "in" : "out",
		io->port, io->size);

	/*
	 * Every port access is a guest step, so this is where guest time comes
	 * from. Advancing before the device sees it means a device may assume the
	 * clock has moved since the previous exit but not since this one.
	 */
	vm_clock_advance(vm, VM_CLOCK_NS_PER_IO);

	for (i = 0; i < vm->ndevs; i++) {
		struct device_ops *d = vm->devs[i];
		uint16_t port;
		uint32_t b;

		/*
		 * A device that declares a port window owns it outright. A
		 * device with no window (0,0) is offered everything, which is
		 * reserved for devices that really do decode by port value
		 * themselves.
		 *
		 * A device with no port handler at all is skipped outright: it
		 * cannot answer, and pretending it might is not harmless,
		 * because a multi-byte OUT is replayed per byte and a windowless
		 * "device" that never sets handled leaves every exit looking
		 * unhandled. virtio-input is an MMIO PCI function and has no
		 * business being offered port 0xE9.
		 */
		if (d->pio_in == NULL && d->pio_out == NULL)
			continue;
		if (d->pio_count != 0 &&
		    (io->port < d->pio_base ||
		     io->port + io->size * io->count > (unsigned)d->pio_base +
						       d->pio_count))
			continue;

		/* KVM gives one exit per string-I/O iteration; the count tells us
		 * how many consecutive accesses to replay. */
		for (b = 0; b < io->count; b++) {
			port = (uint16_t)(io->port + b * io->size);

			if (io->direction == KVM_EXIT_IO_OUT) {
				uint32_t v = 0;
				memcpy(&v, data + b * io->size,
				       (size_t)io->size);
				if (d->pio_out != NULL) {
					d->pio_out(vm, vm->dev_data[i], port,
						   io->size, v);
					handled = 1;
				}
			} else {
				if (d->pio_in != NULL) {
					uint32_t v = d->pio_in(vm,
							       vm->dev_data[i],
							       port, io->size);
					memcpy(data + b * io->size, &v,
					       (size_t)io->size);
					handled = 1;
				}
			}
		}
	}

	if (!handled) {
		/* Reads should not hang the guest on an unknown port. */
		note_unhandled_pio(vm, io->port, io->size,
				   io->direction == KVM_EXIT_IO_IN);
		if (io->direction == KVM_EXIT_IO_IN)
			memset(data, 0xFF, (size_t)io->size * io->count);
	}
	return 0;
}

/*
 * Dispatch one MMIO exit to the device that owns the address. Devices register a
 * window (mmio_base/mmio_size), so vm.c never needs to know what PCI or virtio
 * looks like -- adding another MMIO device is a registration, not an edit here.
 */
static int handle_mmio(struct vm *vm, struct kvm_run *run)
{
	uint64_t addr = run->mmio.phys_addr;
	int width = (int)run->mmio.len;
	uint8_t *data = run->mmio.data;
	uint64_t value = 0;
	int i;

	if (width != 1 && width != 2 && width != 4 && width != 8)
		return 0;

	log_msg(pio_trace_level(vm), "exit %d: MMIO %s phys=0x%llx size=%d",
		run->exit_reason, run->mmio.is_write ? "write" : "read",
		(unsigned long long)addr, width);

	if (run->mmio.is_write)
		for (i = 0; i < width; i++)
			value |= (uint64_t)data[i] << (8 * i);

	for (i = 0; i < vm->ndevs; i++) {
		struct device_ops *d = vm->devs[i];

		if (d->mmio_size == 0 || d->mmio_base == 0)
			continue;       /* 0 window: reached through PCI */
		if (addr < d->mmio_base || addr >= d->mmio_base + d->mmio_size)
			continue;

		if (run->mmio.is_write) {
			if (d->mmio_write != NULL)
				d->mmio_write(vm, vm->dev_data[i], addr, width,
					      (uint32_t)value);
			return 1;
		}
		if (d->mmio_read != NULL)
			value = d->mmio_read(vm, vm->dev_data[i], addr, width);
		for (i = 0; i < width; i++)
			data[i] = (uint8_t)(value >> (8 * i));
		return 1;
	}

	/*
	 * Last resort: a PCI function's MMIO window. Where a BAR lands is only
	 * known after the guest has assigned it, so it cannot be a fixed device
	 * window here; the bridge resolves the address to a function.
	 */
	if (vm->pci != NULL) {
		uint32_t result = 0;

		if (pci_host_mmio(vm, vm->pci, addr, width,
				  run->mmio.is_write ? 1 : 0, value, &result)) {
			if (!run->mmio.is_write)
				for (i = 0; i < width; i++)
					data[i] = (uint8_t)(result >> (8 * i));
			return 1;
		}
	}
	return 0;
}

/*
 * The one number a firmware port needs: how many accesses went unanswered.
 *
 * A UEFI boot that stops early almost always stopped because a device it probed
 * was not there, and those probes are scattered across thousands of log lines.
 * Saying the count at the end turns "it hung" into "the SMBus controller is not
 * implemented", which is the answer the person running it actually wanted.
 */
static void vm_report_unhandled(const struct vm *vm)
{
	if (vm->unhandled_io == 0 && vm->unhandled_mmio == 0)
		log_debug("run: every guest access was answered");
	else
		log_warn("run: %lu unhandled I/O and %lu unhandled MMIO exit(s); "
			 "each one is a device this VMM does not have yet",
			 vm->unhandled_io, vm->unhandled_mmio);
}

/*
 * Raise the line of any device that has an interrupt waiting.
 *
 * Called once per loop iteration, just before KVM_RUN. A device sets its
 * pending flag when it queues something the guest should notice; the flag is
 * cleared here once the line has been raised, because the level stays asserted
 * in the irqchip until the guest's handler acknowledges it. Re-raising on every
 * iteration would work too -- the line is level-triggered -- but it would also
 * keep asserting after the guest had read the byte, which turns a single
 * keystroke into an interrupt storm on a guest that is slow to acknowledge.
 */
/*
 * How many consecutive HLT exits with nothing to do before the run is declared
 * over. A guest that halts with interrupts enabled and no device producing one
 * is genuinely stuck; the limit just stops the loop spinning forever on it.
 */
#define VM_IDLE_LIMIT 2000000

static unsigned long vm_idle_rounds;

/*
 * Is the guest waiting for an interrupt rather than finished?
 *
 * RFLAGS.IF set means the guest has said it is willing to be interrupted, so a
 * halt is a sleep. With IF clear a halt can only be woken by a non-maskable
 * interrupt or reset, which is "the guest stopped" in every case this VMM
 * cares about.
 */
static void vm_service_irq(struct vm *vm);

static int vm_guest_is_idle(struct vm *vm)
{
	struct kvm_regs regs;

	if (kvm_vcpu_get_regs(&vm->vcpu, &regs) < 0)
		return 0;
	return (regs.rflags & 0x200) != 0;
}

/*
 * One round of "the guest is asleep": service everything that could wake it,
 * give the vCPU a chance to take the interrupt, and report whether anything
 * happened.
 *
 * Returning 1 means the guest is still idle, 0 means it was woken (or nothing
 * can ever wake it), -1 means this run should end.
 */
static int vm_idle_step(struct vm *vm)
{
	int di;

	if (++vm_idle_rounds > VM_IDLE_LIMIT) {
		log_warn("vm: guest has been idle for %lu rounds with no device "
			 "producing an interrupt", vm_idle_rounds);
		return -1;
	}
	vm_service_irq(vm);
	vm_hostinput_pump(vm);
	for (di = 0; di < vm->ndevs; di++) {
		const struct device_ops *dop = vm->devs[di];

		if (dop != NULL && dop->pump != NULL)
			dop->pump(vm->dev_data[di]);
	}
	/*
	 * Re-enter the vCPU. Whatever comes back is a real exit that the main
	 * loop must handle exactly once: returning 0 here means "leave the idle
	 * path", and the caller's switch then dispatches it.
	 *
	 * This used to run the vCPU and *also* let the main loop handle an exit
	 * it had not seen, which meant an I/O exit produced by the woken guest
	 * was processed twice -- one `out 0xE9` delivered its byte twice, and a
	 * stop-bit test that counted output saw a duplicated character.
	 */
	if (kvm_vcpu_run(&vm->vcpu) < 0) {
		log_error("%s", kvm_last_error());
		return -1;
	}
	return 1;
}

static void vm_service_irq(struct vm *vm)
{
	int i;

	if (!vm->irqchip)
		return;
	for (i = 0; i < vm->ndevs; i++) {
		const struct device_ops *ops = vm->devs[i];
		int want;

		if (ops == NULL || ops->irq < 0 || ops->irq_pending == NULL)
			continue;
		/*
		 * Level-triggered, and the level is the device's own state.
		 *
		 * A PS/2 controller holds IRQ 1 up until its output buffer is
		 * read; it does not pulse it once and hope. Pulsing here lost
		 * the second byte of every extended key: the line went up, the
		 * PIC would not deliver it because the handler for the first
		 * byte was still in service, the device cleared its pending
		 * flag anyway, and by the time the handler acknowledged, there
		 * was nothing left to re-assert. Arrows only ever delivered
		 * their 0xE0 prefix.
		 *
		 * So the flag is not cleared here. The device clears it when the
		 * reason for it is gone (the buffer empties), and this loop only
		 * tracks whether the line is currently up so it is not re-raised
		 * on every iteration for no reason.
		 */
		want = ops->irq_pending(vm->dev_data[i]) ? 1 : 0;
		if (want == vm->irq_asserted[i])
			continue;
		if (kvm_vm_set_irq_line(&vm->kvmvm, (uint32_t)ops->irq,
					want) < 0) {
			log_warn("vm: could not %s IRQ %d for %s",
				 want ? "raise" : "lower", ops->irq, ops->name);
			continue;
		}
		vm->irq_asserted[i] = want;
	}
}

int vm_run(struct vm *vm)
{
	static const char *const exit_names[] = {
		[KVM_EXIT_UNKNOWN] = "UNKNOWN",
		[KVM_EXIT_EXCEPTION] = "EXCEPTION",
		[KVM_EXIT_IO] = "IO",
		[KVM_EXIT_HYPERCALL] = "HYPERCALL",
		[KVM_EXIT_DEBUG] = "DEBUG",
		[KVM_EXIT_HLT] = "HLT",
		[KVM_EXIT_MMIO] = "MMIO",
		[KVM_EXIT_IRQ_WINDOW_OPEN] = "IRQ_WINDOW_OPEN",
		[KVM_EXIT_SHUTDOWN] = "SHUTDOWN",
		[KVM_EXIT_FAIL_ENTRY] = "FAIL_ENTRY",
		[KVM_EXIT_INTR] = "INTR",
		[KVM_EXIT_INTERNAL_ERROR] = "INTERNAL_ERROR",
	};

	if (vm == NULL || vm->vcpu.run == NULL)
		return -1;

	for (;;) {
		struct kvm_regs regs;

		/*
		 * Give the guest any interrupt a device is holding for it
		 * before entering the vCPU again.
		 *
		 * This is the whole of the "device wants an interrupt" contract:
		 * a device sets irq_pending, and the line is raised here, once
		 * the guest has finished whatever it was doing and is about to
		 * run again. Raising it in the middle of servicing the I/O exit
		 * that queued the byte would be driven from the device's own
		 * call stack inside handle_pio(); doing it here means the guest
		 * sees the interrupt only after it has completed the OUT it was
		 * executing, which is the ordering a real chip enforces.
		 */
		vm_service_irq(vm);

		/*
		 * Host keys, if this build has them. Between exits is the only
		 * safe point: the guest is not running, so queueing into a
		 * device cannot race with the device servicing itself.
		 */
		vm_hostinput_pump(vm);

		/* Devices with work to do between exits: a scripted typist
		 * releasing the next keystroke, for example. */
		{
			int di;

			for (di = 0; di < vm->ndevs; di++) {
				const struct device_ops *dop = vm->devs[di];

				if (dop != NULL && dop->pump != NULL)
					dop->pump(vm->dev_data[di]);
			}
		}

		/* RIP before entry: the guest's faulting instruction is the one
		 * that was about to run, and after KVM_RUN the registers are
		 * already past it. Best effort -- a failure just prints 0. */
		if (kvm_vcpu_get_regs(&vm->vcpu, &regs) == 0)
			vm->last_rip = regs.rip;

		/*
		 * Raise any line a device wants BEFORE entering, and do not
		 * raise another while the guest is still inside an I/O exit: a
		 * handler that writes the end-of-interrupt command caused a
		 * second interrupt to be taken before its own `iret`, so the
		 * outer frame was abandoned. The flag is level-triggered, so
		 * anything missed here is raised on the next pass.
		 */
		if (kvm_vcpu_run(&vm->vcpu) < 0) {
			log_error("%s", kvm_last_error());
			return -1;
		}

		switch (vm->vcpu.run->exit_reason) {
		case KVM_EXIT_IO:
			handle_pio(vm, vm->vcpu.run);
			break;

		case KVM_EXIT_HLT:
			/*
			 * A halted guest with interrupts enabled is *idle*, not
			 * finished.
			 *
			 * This is the difference between a machine that waits
			 * for its keyboard and one that gives up: real firmware
			 * spends most of its life at `sti; hlt` waiting for the
			 * next interrupt, and a boot menu that has drawn itself
			 * and stopped is exactly this state. Treating HLT as
			 * "the guest is done" ended the run at the first idle
			 * moment, and the naive fix -- polling from the guest
			 * instead -- never works either, because a guest busy in
			 * registers produces no exits, so no device is ever
			 * serviced and the key is never delivered.
			 *
			 * Here the run loop stays in control: it services
			 * devices, raises any line a device wants, and re-enters
			 * the vCPU. KVM_RUN on a halted vCPU with an interrupt
			 * pending returns almost immediately, which is what makes
			 * this a wait rather than a spin. When nothing can wake
			 * the guest, kvm_idle_once() reports it and the run ends
			 * for the old reason.
			 */
			log_debug("exit %d: HLT in %s (guest idle if IF is set)",
				  KVM_EXIT_HLT, kvm_vcpu_mode_name(&vm->vcpu));
			if (!vm_guest_is_idle(vm)) {
				vm_report_unhandled(vm);
				return 0;
			}
			if (vm_idle_step(vm) < 0) {
				vm_report_unhandled(vm);
				return 0;
			}
			/*
			 * vm_idle_step() has already re-entered the vCPU, so its
			 * exit must be handled now, not on a fresh iteration. In
			 * practice it is either the same HLT (nothing woke the
			 * guest) or the I/O exit of a handler that is now running.
			 */
			if (vm->vcpu.run->exit_reason == KVM_EXIT_IO) {
				handle_pio(vm, vm->vcpu.run);
				continue;
			}
			if (vm->vcpu.run->exit_reason != KVM_EXIT_HLT) {
				vm_report_unhandled(vm);
				return 0;
			}
			continue;

		case KVM_EXIT_SHUTDOWN:
		case KVM_EXIT_INTERNAL_ERROR:
			log_error("fatal vCPU exit: %s",
				  vm->vcpu.run->exit_reason == KVM_EXIT_SHUTDOWN ?
				  "SHUTDOWN (triple fault)" :
				  "INTERNAL_ERROR (bad vCPU state)");
			return -1;

		case KVM_EXIT_FAIL_ENTRY:
			log_error("KVM_EXIT_FAIL_ENTRY: hardware entry error "
				  "0x%llx",
				  (unsigned long long)vm->vcpu.run->fail_entry.hardware_entry_failure_reason);
			return -1;

		case KVM_EXIT_EXCEPTION: {
			/* KVM does not intercept every fault: #UD/#GP/#PF are only
			 * reported when the guest has no handler the kernel can use
			 * (or when KVM is asked to). When it happens, the vector and
			 * error code are all we get -- so decode the guest's own IDT
			 * to say whether a handler existed at all. */
			unsigned vec = vm->vcpu.run->ex.exception;
			static const char *const names[32] = {
				[0] = "#DE divide", [1] = "#DB debug",
				[3] = "#BP breakpoint", [4] = "#OF overflow",
				[5] = "#BR bound", [6] = "#UD undefined",
				[7] = "#NM no-math", [8] = "#DF double fault",
				[10] = "#TS bad TSS", [11] = "#NP segment not present",
				[12] = "#SS stack fault", [13] = "#GP general protection",
				[14] = "#PF page fault", [16] = "#MF x87",
				[17] = "#AC alignment", [19] = "#XM SIMD",
			};
			struct kvm_idt_entry e;

			log_error("guest exception %u (%s), error code 0x%llx, "
				  "rip=0x%llx", vec,
				  vec < 32 && names[vec] ? names[vec] :
				  "reserved",
				  (unsigned long long)
				  vm->vcpu.run->ex.error_code,
				  (unsigned long long)vm->last_rip);

			if (kvm_vcpu_idt_lookup(&vm->vcpu, vm->ram, vm->ram_size,
						vec, &e) == 0) {
				if (!e.present)
					log_error("IDT[%u] is not present: the "
						  "fault escalates to a triple "
						  "fault", vec);
				else
					/* 64-bit gate: the offset is 64 bits wide, so print
					 * it as such -- truncating it to 32 bits hid exactly
					 * the field that the 16-byte gate layout moves. */
					log_error("IDT[%u] offset=0x%llx "
						  "selector=0x%04x ist=%u dpl=%u "
						  "type=0x%x", vec,
						  (unsigned long long)e.offset,
						  e.selector, e.ist, e.dpl, e.type);
			}
			return -1;
		}

		case KVM_EXIT_MMIO: {
			/* MMIO is how a PCI device's BARs work: the guest cannot
			 * tell them from RAM, so the CPU traps and we emulate.
			 * An unhandled access is fatal on purpose -- returning
			 * zeroes would let a driver believe a write landed. */
			struct kvm_run *run = vm->vcpu.run;
			int handled;

			handled = handle_mmio(vm, run);
			if (!handled) {
				/* The address and the size are the whole point: they
				 * name the device that is missing. */
				vm->unhandled_mmio++;
				log_error("unhandled MMIO %s at phys 0x%llx "
					  "size %d",
					  run->mmio.is_write ? "write" : "read",
					  (unsigned long long)run->mmio.phys_addr,
					  run->mmio.len);
				return -1;
			}
			break;
		}

		case KVM_EXIT_INTR:
			/* Signal delivered to us; not an error, just resume. */
			break;

		default:
			log_error("unhandled vCPU exit %d (%s)",
				  vm->vcpu.run->exit_reason,
				  vm->vcpu.run->exit_reason <
				  (int)(sizeof(exit_names) /
					sizeof(exit_names[0])) &&
				  exit_names[vm->vcpu.run->exit_reason] ?
				  exit_names[vm->vcpu.run->exit_reason] : "?");
			return -1;
		}
	}
}
