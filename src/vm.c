/*
 * vm.c - VM lifecycle, guest memory, real-mode entry state and the run loop.
 *
 * This file owns policy; kvm.c owns ioctls. Anything KVM-specific is a call
 * into kvm.c so the run loop reads like a state machine instead of a pile of
 * ioctl error checks.
 */
#include <errno.h>
#include <stdlib.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "bootimage.h"
#include "bootinfo_build.h"
#include "log.h"
#include "pci.h"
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

int vm_allocate_ram(struct vm *vm)
{
	long page;

	if (vm == NULL)
		return -1;

	page = sysconf(_SC_PAGESIZE);
	if (page <= 0)
		page = 4096;

	vm->ram_size = VM_RAM_SIZE;
	if (vm->ram_size % (size_t)page != 0)
		vm->ram_size = VM_RAM_SIZE + (size_t)page -
			       (VM_RAM_SIZE % (size_t)page);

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
		 * A device that declares a port window owns it outright. Only a
		 * device with no window (0,0) is offered everything, which is the
		 * old behaviour and is now reserved for devices that really do
		 * decode by port value themselves.
		 */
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
		log_warn("unhandled I/O %s port=0x%03x size=%d",
			 io->direction == KVM_EXIT_IO_IN ? "in" : "out",
			 io->port, io->size);
		/* Reads should not hang the guest on an unknown port. */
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

		/* RIP before entry: the guest's faulting instruction is the one
		 * that was about to run, and after KVM_RUN the registers are
		 * already past it. Best effort -- a failure just prints 0. */
		if (kvm_vcpu_get_regs(&vm->vcpu, &regs) == 0)
			vm->last_rip = regs.rip;

		if (kvm_vcpu_run(&vm->vcpu) < 0) {
			log_error("%s", kvm_last_error());
			return -1;
		}

		switch (vm->vcpu.run->exit_reason) {
		case KVM_EXIT_IO:
			handle_pio(vm, vm->vcpu.run);
			break;

		case KVM_EXIT_HLT:
			/* Reporting the mode here is what turns "the guest printed
			 * nothing" into a one-line answer: if this says 32-bit, the
			 * guest never completed the long-mode transition. */
			log_debug("exit %d: HLT in %s", KVM_EXIT_HLT,
				  kvm_vcpu_mode_name(&vm->vcpu));
			return 0;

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
