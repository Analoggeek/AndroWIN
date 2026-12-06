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
/*
 * Room for the full machine a firmware boot gets: serial, debugport, debugcon,
 * fw_cfg, PCI host, virtio-blk, virtio-input, AHCI, the i8042 and the
 * current slot. Eight was exactly enough until the PS/2 controller arrived and
 * the last device silently failed to register -- which showed up as "the boot
 * disk is missing", not as "the keyboard took its slot", because devices are
 * added in order and the one that ran out of room was added last.
 */
#define VM_MAX_DEVICES 12
#define VM_MAX_MMIO_WINDOWS 8

/* The firmware ROM slot. RAM is slot 0; a second slot is the only way to have
 * memory above 4 GiB - RAM_SIZE -- there is no way to express the gap inside a
 * single slot. */
/** Two slots for the pflash pair: VARS below, CODE at the top of 4 GiB. */
#define VM_FW_VARS_SLOT 1
#define VM_FW_CODE_SLOT 2
/** Device MMIO windows (PCI BARs, the IOAPIC, the LAPIC) take slots above. */
#define VM_MMIO_SLOT_MIN 3
/**
 * The high-memory window, for firmware.
 *
 * A PC with 4 GiB of RAM does not have 4 GiB contiguous from address 0: the
 * firmware, the MMIO apertures and the PCI windows sit just below 4 GiB, so the
 * usable RAM continues *above* 4 GiB. KVM expresses that as a second region,
 * because one slot cannot describe a gap.
 *
 * OVMF's PEI phase does not merely tolerate this -- it relies on it. After
 * TemporaryRamMigration the DXE core runs from a buffer it allocates above
 * 4 GiB, so a machine with no memory there either executes zeroes (the symptom
 * seen on 2026-12-05: a fetch at 0x10090fef2) or, worse, silently aliases.
 *
 * This window is RAM, not a mirror: writes stay, and the E820 map advertises it
 * so a guest that does not probe for it still finds it.
 */
#define VM_HIGH_RAM_SLOT 7
#define VM_HIGH_RAM_SIZE (64u * 1024u * 1024u)   /* 64 MiB above 4 GiB     */

struct vm {
	struct kvm_system kvm;
	struct kvm_vm kvmvm;
	struct kvm_vcpu vcpu;

	void *ram;             /* host pointer to the low guest RAM           */
	size_t ram_size;
	/*
	 * RAM above 4 GiB. Separate from `ram` because a memory slot describes
	 * one contiguous range and the low RAM ends at the 4 GiB boundary, not
	 * at the end of RAM. See VM_HIGH_RAM_SIZE.
	 */
	void *high_ram;
	size_t high_ram_size;

	struct device_ops *devs[VM_MAX_DEVICES];
	void *dev_data[VM_MAX_DEVICES];
	/*
	 * The current level of each slot's legacy IRQ line, so a level-triggered
	 * device is raised once and held rather than pulsed. See vm_service_irq().
	 */
	int irq_asserted[VM_MAX_DEVICES];
	int ndevs;

	/*
	 * Optional PCI host bridge, set by main.c after registration. A guest
	 * assigns BARs at run time, so the bridge is the only thing that knows
	 * where a PCI function's MMIO window ended up; the run loop asks it as a
	 * last resort before declaring an MMIO exit unhandled.
	 */
	struct pci_host *pci;

	/* Device MMIO windows mapped by vm_map_mmio_window(), see vm.c. */
	struct mmio_window {
		void    *host;
		uint64_t gpa;
		uint64_t size;
		unsigned slot;
		char     name[32];
	} mmio_windows[VM_MAX_MMIO_WINDOWS];
	int n_mmio_windows;

	/* Devices that want a direct host sink (console) get it from here. */
	int io_log_level;

	/*
	 * Counts of guest accesses no device answered. A firmware boot's first
	 * real question is "what is missing"; a number at the end of the run
	 * answers it without reading the whole log, and a test can assert zero.
	 */
	unsigned long unhandled_io;
	unsigned long unhandled_mmio;

	/* Set once KVM_CREATE_IRQCHIP has succeeded, before any vCPU exists.
	 * The kernel refuses the ioctl afterwards, and an older kernel accepted
	 * it and gave the vCPU no local APIC at all. */
	int irqchip_pic;

	/* Set once the in-kernel irqchip and PIT exist. Reported at startup and
	 * asserted by the firmware acceptance test, because "firmware hung
	 * waiting for a timer interrupt" and "firmware hung for its own reasons"
	 * look the same from the guest's output. */
	int irqchip;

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

/*
 * The PC interrupt hardware: an 8259 pair, an IOAPIC and a 8254 PIT.
 *
 * Every one of these comes from KVM rather than from this VMM. KVM already has
 * a correct in-kernel implementation, including the part that is genuinely hard
 * -- deciding whether a given interrupt should be delivered to the local APIC or
 * down to the legacy PIC. A second implementation here would be a second set of
 * bugs, and the guest would find them before we did.
 *
 * Why a firmware boot needs this just as much as a Linux boot: UEFI's PEI phase
 * programs the 8254 to measure the CPU's frequency (TimerLib), programs the
 * IOAPIC while it builds its interrupt routing, and reads the local APIC's
 * spurious-vector register to discover that an APIC exists at all. None of that
 * is optional because none of it is guarded by a capability the firmware asks
 * about -- it is all "a PC has these".
 *
 * Must be called after the vCPU exists (KVM_CREATE_PIT2 ties the PIT to the
 * vCPU's irqchip) and before the first KVM_RUN.
 */
int  vm_create_irqchip(struct vm *vm);

/* 1 if the guest will find an irqchip, 0 if not. Set by vm_create_irqchip(). */
int  vm_has_irqchip(const struct vm *vm);

int  vm_add_device(struct vm *vm, const struct device_ops *ops, void *data);

/*
 * Expose the KVM VM handle so firmware.c can register its two slots. The
 * alternative -- a vm_map_region() wrapper -- would have to learn about the
 * CODE/VARS split, which is firmware policy, not VM policy.
 */
struct kvm_vm *vm_kvm(struct vm *vm);

/*
 * Back a device MMIO window with RAM so accesses reach the run loop as
 * KVM_EXIT_MMIO instead of faulting, and record it as *mmio for logs.
 *
 * A device window is memory that does not have a device behind it: the guest
 * writes a register, KVM cannot satisfy the access from RAM, and hands it to us
 * as an exit. Without a mapping behind it the access is a machine check, which
 * is why every PCI BAR needs one.
 */
int  vm_map_mmio_window(struct vm *vm, uint64_t guest_phys, uint64_t size,
			const char *name);

/*
 * Architectural reset state: CS:IP = F000:FFF0, CS base 0xFFFF0000 with a
 * 64 KiB limit and the "unreal mode" D bit clear, every other segment base 0,
 * CR0 = 0x60000010 (CD and NW set, PE clear), paging off, EFER zero, and a
 * 64-bit GDT installed whose CS descriptor is a flat 4 GiB code segment.
 *
 * Why the GDT: a CPU in real mode cannot leave it without a descriptor table,
 * and firmware loads its own GDT before switching. The reset value
 * GDTR.base = 0xFFFF0000 / limit = 0xFFFF is a holdover that only works on real
 * hardware; KVM insists on a valid GDT before the guest can run in protected
 * mode, and OVMF's SEC phase does exactly that within its first few hundred
 * instructions. Installing one flat GDT here is what makes that possible.
 *
 * RAM contents are not touched.
 */
int  vm_setup_reset_state(struct vm *vm);

/*
 * Store a flat 64-bit GDT in guest RAM and return its address, or 0 on failure.
 * The descriptor at 0x08 is 4 GiB flat code, 0x10 is 4 GiB flat data, both as
 * in the Linux boot protocol -- the layout OVMF loads into LDTR/GDTR is its own,
 * but a *valid* one at reset is what the guest needs.
 */
uint64_t vm_install_flat_gdt(struct vm *vm, uint64_t gpa);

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
