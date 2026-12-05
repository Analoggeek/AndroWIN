#ifndef VMMON_VM_H
#define VMMON_VM_H

/*
 * vm.h - the virtual machine as the rest of the VMM sees it.
 *
 * Layering:
 *   main.c        CLI + config, owns nothing
 *   vm.c          lifecycle, memory, real-mode setup, KVM_RUN loop
 *   devices       PIO/MMIO handlers, reached only through device_ops
 *   kvm.c         raw ioctls, no policy
 *
 * Keeping vm.c free of <linux/kvm.h> would be nice but the run loop needs
 * kvm_run fields; instead vm.c is the ONLY file besides kvm.c that includes
 * kvm.h, which keeps the ioctl surface contained to two files.
 */
#include <stdint.h>

#include "devices.h"
#include "kvm.h"

/*
 * 2 MiB of low RAM.
 *
 * Why 2 MiB and not 1: long mode set up by our guest uses 2 MiB pages, so the
 * first identity mapping covers 0x00000..0x1FFFFF. Backing only 1 MiB would
 * leave half of that "valid" mapping pointing at memory KVM has never heard of,
 * and the first guest access there is a KVM_EXIT_MMIO instead of silent RAM.
 * A real PC also has a hole at 0xA0000 (VGA); we keep the region contiguous
 * until the framebuffer milestone.
 */
#define VM_RAM_SIZE   (2u * 1024u * 1024u)
#define VM_GUEST_BASE 0x00000000u     /* guest physical address of RAM       */
#define VM_ENTRY_ADDR 0x00007C00u     /* 0000:7C00, classic load address     */
#define VM_BOOT_SECTOR_SIZE 512u      /* only the MBR is entered in real mode */
#define VM_MAX_DEVICES 8

struct vm {
	struct kvm_system kvm;
	struct kvm_vm kvmvm;
	struct kvm_vcpu vcpu;

	void *ram;             /* host pointer to the 64 KiB guest RAM        */
	size_t ram_size;

	struct device_ops *devs[VM_MAX_DEVICES];
	void *dev_data[VM_MAX_DEVICES];
	int ndevs;

	/*
	 * Optional PCI host bridge, set by main.c after registration. A guest
	 * assigns BARs at run time, so the bridge is the only thing that knows
	 * where a PCI function's MMIO window ended up; the run loop asks it as a
	 * last resort before declaring an MMIO exit unhandled.
	 */
	struct pci_host *pci;

	/* Devices that want a direct host sink (console) get it from here. */
	int io_log_level;

	/* RIP at the last KVM_RUN entry, for exception diagnostics. */
	uint64_t last_rip;

	/*
	 * Guest time, in nanoseconds, advanced by the run loop itself.
	 *
	 * A device that needs to model duration -- a UART's shift register, a
	 * timer, a DMA burst -- must not read the host clock: on the fake-KVM
	 * shim the host clock runs in microseconds per instruction, and on real
	 * KVM the same guest would take a wildly different time. Neither is a
	 * property of the guest. This counter is: it is derived from the number
	 * of I/O exits the guest has caused, which is the guest's own behaviour
	 * and is identical under both runners.
	 */
	uint64_t clock_ns;
};

int  vm_init(struct vm *vm);
void vm_destroy(struct vm *vm);

/*
 * Choose the RAM size before vm_allocate_ram(). The default is VM_RAM_SIZE,
 * which is the small machine our own payloads assume; a Linux kernel needs
 * more, and the size has to be decided before KVM is told about the memory.
 * Rounded up to a page here, so callers can pass a round MiB count.
 */
int  vm_set_ram_size(struct vm *vm, uint64_t bytes);

int  vm_add_device(struct vm *vm, const struct device_ops *ops, void *data);

/* Register RAM with KVM. Must be called after vm_init, before vm_start. */
int  vm_allocate_ram(struct vm *vm);

/*
 * Write the VMM -> guest handoff structures (E820 memory map) into guest RAM at
 * BOOTINFO_GPA. Must be called after vm_allocate_ram(), before vm_run().
 */
int  vm_build_bootinfo(struct vm *vm, uint32_t image_bytes);

/*
 * Place the boot image (MBR + payload) in the reserved window at
 * BOOT_IMAGE_GPA so the guest can reach it without a disk controller.
 * Must be called after vm_allocate_ram() and before vm_build_bootinfo().
 */
int  vm_stage_boot_image(struct vm *vm, const void *data, size_t len);

/* Copy a length-checked guest image into RAM at guest_phys. */
int  vm_load_image(struct vm *vm, const void *data, size_t len,
		   uint64_t guest_phys);

/*
 * Real-mode reset state: RFLAGS=0x2, RIP=entry, all segment bases 0 with
 * 64 KiB limits, CR0.PE=0. Does not touch RAM contents.
 *
 * Note: switching to protected mode is deliberately NOT done here. Loading a
 * GDT and setting CR0.PE is guest policy -- every bootloader does it itself,
 * and keeping the VMM out of it means we have no mode model to maintain.
 */
int  vm_setup_real_mode(struct vm *vm, uint16_t cs, uint16_t ip);

/* Run until HLT or a fatal exit. Returns 0 on HLT, -1 on error. */
int  vm_run(struct vm *vm);

/*
 * 64-bit entry state for a Linux kernel (see vm_setup_long_mode in vm.c).
 *
 * Sets CR0.PG|PE, CR4.PAE and EFER.LME, a flat 64-bit GDT at `gdt_gpa`, the
 * segment caches the boot protocol requires (CS 0x10, DS/ES/SS 0x18),
 * RIP = `rip`, CR3 = `page_table_gpa` and RSI = `boot_params_gpa`.
 *
 * The page tables and the GDT must already be in guest RAM; this function only
 * points the CPU at them.
 */
int  vm_setup_long_mode(struct vm *vm, uint64_t rip, uint64_t boot_params_gpa,
			uint64_t page_table_gpa, uint64_t gdt_gpa);

/*
 * Guest-nanosecond clock.
 *
 * Advanced once per I/O exit, so it is a measure of guest activity, not of wall
 * time. Devices may read it; only the run loop may advance it.
 */
#define VM_CLOCK_NS_PER_IO 1000u
uint64_t vm_clock_ns(void);
void     vm_clock_advance(struct vm *vm, uint64_t ns);

#endif /* VMMON_VM_H */
