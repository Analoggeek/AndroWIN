/*
 * main.c - CLI entry point.
 *
 * Two ways to boot:
 *   -g <flat binary>  milestones 1-5: raw code entered at 0000:7C00 with no
 *                     assumption about what it is (a mode-switch test, say).
 *   -d <disk image>   milestone 6+: a boot image. The MBR is entered exactly as a
 *                     BIOS would enter it (AX=0xAA55, EBX=image GPA), the image
 *                     is also attached as a virtio-blk disk, and the rest of the
 *                     image is staged in RAM for the payload. Use -d alone: it
 *                     implies its own entry sector.
 *
 * Without either flag the binary still builds and runs on hosts with no
 * /dev/kvm, which keeps `make test` usable in CI containers.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "acpi.h"
#include "bootimage.h"
#include "bootinfo.h"
#include "pci.h"
#include "debugcon.h"
#include "debugport.h"
#include "fwcfg.h"
#include "firmware.h"
#include "image.h"
#include "linuxboot.h"
#include "log.h"
#include "serial.h"
#include "vm.h"
#include "ahci.h"
#include "virtio_blk.h"
#include "hostinput.h"
#include "i8042.h"
#include "virtio_input.h"
#include "vmmon.h"

static void usage(FILE *out, const char *argv0)
{
	fprintf(out,
		"usage: %s [-g guest.bin] [-v]... [-q]\n"
		"\n"
		"options:\n"
		"  -g, --guest PATH      flat 16-bit guest binary, loaded at 0000:7C00\n"
		"  -d, --disk PATH       boot image (512-byte MBR + payload) attached\n"
		"                        as a virtio-blk disk and entered at 0x7C00\n"
		"  -K, --kernel PATH     boot this bzImage with the Linux boot protocol\n"
		"                        (64-bit entry, no firmware; needs /dev/kvm)\n"
		"  -a, --append STRING   kernel command line (default: %s)\n"
		"  -m, --mem MIB         guest RAM for --kernel, 16..1024 (default 128)\n"
		"  -i, --initrd PATH     initramfs (cpio, optionally gzipped) to hand\n"
		"                        to the kernel as its initial ramdisk\n"
		"  -k, --keys STRING     scripted keystrokes (both keyboards)\n"
		"      --no-window       never open the SDL host window\n"
		"  -b, --baud RATE       COM1 line rate; 0 (default) is unthrottled and\n"
		"                        makes LSR.THRE read as a constant, any other\n"
		"                        value makes a driver poll for it\n"
		"  -h, --help            show this help and exit\n"
		"  -V, --version         print version and exit\n"
		"  -v, --verbose         more logging (repeat: -vv shows I/O exits)\n"
		"  -q, --quiet           errors only\n"
		"\n"
		"guest binaries drive the emulated 16550 on COM1 (0x3f8-0x3ff); the\n"
		"VMM prints transmitted bytes to stdout. milestone %d.\n",
		argv0, LINUX_DEFAULT_CMDLINE, VMMON_MILESTONE);
}

static void print_version(void)
{
	printf("%s %s (milestone %d)\n",
	       VMMON_NAME, VMMON_VERSION, VMMON_MILESTONE);
}

/*
 * Validate the image before it touches RAM: a bad image must fail with a clear
 * message, not by executing whatever bytes happen to be at 0x7C00.
 */
static int check_boot_image(const char *path, const void *data, size_t len)
{
	enum bootimage_status st = bootimage_check(data, len);

	if (st == BOOTIMAGE_OK)
		return 0;

	log_error("disk: %s: %s", path, bootimage_status_name(st));
	return VMMON_ERUNTIME;
}

/* Returns 0 on success, or an exit code. */
/*
 * Where things go in guest RAM for a Linux boot. All of these are below
 * 0x100000 so they are inside the first megabyte the kernel expects to find
 * a loader's leftovers in, and none of them overlap the kernel image itself
 * (0x100000 and up) or our own boot images (0x7C00, 0x80000, which this path
 * does not use).
 */
#define LINUX_BOOT_PARAMS_GPA  0x00007000u   /* one page for the zero page  */
#define LINUX_PAGE_TABLE_GPA   0x00090000u   /* PML4+PDPT+PD, 3 pages      */
#define LINUX_GDT_GPA          0x00095000u   /* 2 entries + null           */
#define LINUX_STACK_GPA        0x00098000u   /* early stack, grows down    */

/*
 * Boot a bzImage.
 *
 * The order here is the protocol, not a preference:
 *   1. parse the header, so we know where the payload goes and how big it is
 *   2. create the VM, RAM, the 64-bit CPU model and the in-kernel irqchip,
 *      the 8254 and a vCPU
 *   3. copy the payload to its load address, then build the zero page, the
 *      command line, the page tables and the GDT -- all of which describe
 *      memory, so they come after the memory exists
 *   4. point the vCPU at the kernel entry and run
 *
 * The firmware is gone: no BIOS, no UEFI, no option ROMs. Everything the
 * kernel is told about the machine, it is told through the zero page or
 * through CPUID, and everything it touches is either RAM or a KVM-emulated
 * device. That is the whole claim this milestone is making.
 */
static int run_linux(const char *kernel_path, const char *initrd_path,
		     const char *cmdline, uint64_t ram_mb, int verbose)
{
	struct vm vm;
	struct serial_dev serial;
	struct debugport_dev debugport;
	struct debugcon_dev debugcon;
	struct pci_host pci;
	struct linux_kernel k;
	struct linux_initrd initrd;
	struct linux_boot_params *params;
	struct linux_e820_entry e820[LINUX_E820_MAX];
	struct linux_e820_reserve reserved[4];   /* zero page, cmdline, */
	                                        /* page tables, initrd */
	void *image = NULL;
	size_t image_len = 0;
	void *initrd_data = NULL;
	size_t initrd_len = 0;
	char err[256];
	unsigned nreserved = 0, i;
	int ne820;
	int rc = VMMON_ERUNTIME;
	uint64_t ram_size = ram_mb * 1024ULL * 1024ULL;

	if (vm_init(&vm) < 0)
		return VMMON_ERUNTIME;
	vm.io_log_level = verbose >= 2 ? LOG_DEBUG : LOG_TRACE;

	/* RAM has to match what we promise the kernel: 2 MiB is too little
	 * for a modern kernel's init, and the zero page would fall outside it. */
	vm_set_ram_size(&vm, ram_size);

	if (vm_allocate_ram(&vm) < 0)
		goto out_vm;

	if (image_load_kernel_file(kernel_path, &image, &image_len) < 0)
		goto out_vm;

	memset(&initrd, 0, sizeof(initrd));
	if (initrd_path != NULL && initrd_path[0] != '\0') {
		if (image_load_initrd_file(initrd_path, &initrd_data,
					   &initrd_len) < 0)
			goto out_vm;
		initrd.data = initrd_data;
	}

	if (linux_kernel_parse(&k, image, image_len, err, sizeof(err)) < 0) {
		log_error("%s: %s", kernel_path, err);
		goto out_image;
	}
	log_info("linux: boot protocol 2.%02x, setup %u bytes, payload %u bytes "
		 "at 0x%x (init_size 0x%x)",
		 k.protocol & 0xff, k.setup_size, k.payload_size,
		 k.load_addr, k.init_size);

	/*
	 * The kernel is bigger than the RAM we just mapped, or the init region
	 * runs past the end of it: refuse now rather than let the kernel
	 * discover RAM that is not there.
	 */
	if ((uint64_t)k.load_addr + k.init_size > ram_size) {
		log_error("linux: kernel needs 0x%llx bytes of RAM from 0x%x, "
			  "but only %llu MiB is configured",
			  (unsigned long long)k.init_size, k.load_addr,
			  (unsigned long long)ram_mb);
		goto out_image;
	}
	if (k.load_addr + k.payload_size > ram_size) {
		log_error("linux: payload ends at 0x%llx, outside %llu MiB of RAM",
			  (unsigned long long)(k.load_addr + k.payload_size),
			  (unsigned long long)ram_mb);
		goto out_image;
	}

	/*
	 * The initrd sits above the kernel's init region. It is placed here
	 * rather than later because the E820 map has to know about it: a
	 * ramdisk the kernel thinks it may allocate over is a ramdisk that gets
	 * overwritten by the first kmalloc.
	 */
	if (initrd_len != 0) {
		if (initrd_len > 0xffffffffULL ||
		    linux_initrd_place(k.load_addr, k.init_size,
				       (uint32_t)initrd_len, ram_size,
				       &initrd.gpa) < 0) {
			log_error("linux: an initrd of %zu bytes does not fit in "
				  "%llu MiB of RAM above the kernel",
				  initrd_len, (unsigned long long)ram_mb);
			goto out_image;
		}
		initrd.size = (uint32_t)initrd_len;

		/*
		 * initrd_addr_max comes from the image. A ramdisk above it is
		 * refused by the kernel with a message on a console we may not
		 * have yet, so it is caught here instead.
		 */
		if (k.hdr.initrd_addr_max != 0 && k.hdr.initrd_addr_max != 0x37ffffff &&
		    (uint64_t)initrd.gpa + initrd.size > k.hdr.initrd_addr_max) {
			log_error("linux: initrd at 0x%x (+0x%x) is above the "
				  "kernel's initrd_addr_max 0x%x",
				  initrd.gpa, initrd.size, k.hdr.initrd_addr_max);
			goto out_image;
		}
		if (vm_load_image(&vm, initrd_data, initrd.size, initrd.gpa) < 0)
			goto out_image;
		log_info("linux: initrd 0x%x..0x%llx (%u bytes, from %s)",
			 initrd.gpa,
			 (unsigned long long)initrd.gpa + initrd.size,
			 initrd.size, initrd_path);
	}

	/*
	 * The payload goes in before the CPU exists, because the CPU will
	 * start executing from it and nothing may write there afterwards.
	 */
	if (vm_load_image(&vm, k.payload, k.payload_size, k.load_addr) < 0)
		goto out_image;

	/*
	 * The ranges the loader itself occupies. These are subtracted from the
	 * memory map, not marked reserved: a kernel may reuse reserved memory
	 * for its own purposes, and our command line is not something it may
	 * reuse.
	 */
	reserved[nreserved].addr = LINUX_BOOT_PARAMS_GPA;
	reserved[nreserved].size = LINUX_BOOT_PARAMS_SIZE;
	nreserved++;
	reserved[nreserved].addr = LINUX_CMDLINE_GPA;
	reserved[nreserved].size = LINUX_CMDLINE_MAX;
	nreserved++;
	reserved[nreserved].addr = LINUX_PAGE_TABLE_GPA;
	reserved[nreserved].size = 0x10000;
	nreserved++;
	if (initrd.size != 0) {
		reserved[nreserved].addr = initrd.gpa;
		reserved[nreserved].size = initrd.size;
		nreserved++;
	}

	ne820 = linux_build_e820(e820, LINUX_E820_MAX, ram_size, reserved,
				 nreserved);
	if (ne820 < 0) {
		log_error("linux: could not build an E820 map");
		goto out_image;
	}

	/*
	 * The zero page. It is built in a host buffer first so the bytes that
	 * go into guest RAM are exactly the bytes the log describes -- a struct
	 * written field by field straight into mmap'd guest memory is very
	 * hard to diff against the protocol.
	 */
	params = calloc(1, LINUX_BOOT_PARAMS_SIZE);
	if (params == NULL)
		goto out_image;
	if (linux_build_boot_params(params, &k, cmdline, LINUX_CMDLINE_GPA,
				    e820, (unsigned)ne820, reserved,
				    nreserved, &initrd) < 0) {
		log_error("linux: could not build boot_params");
		free(params);
		goto out_image;
	}
	if (vm_load_image(&vm, params, LINUX_BOOT_PARAMS_SIZE,
			  LINUX_BOOT_PARAMS_GPA) < 0) {
		free(params);
		goto out_image;
	}
	free(params);

	{
		char line[LINUX_CMDLINE_MAX];

		if (linux_cmdline_copy(line, sizeof(line), cmdline) < 0 ||
		    vm_load_image(&vm, line, sizeof(line),
				  LINUX_CMDLINE_GPA) < 0) {
			log_error("linux: could not place the command line");
			goto out_image;
		}
		log_info("linux: command line: %s", cmdline);
	}

	for (i = 0; i < (unsigned)ne820; i++)
		log_info("linux: e820[%u] 0x%08llx + 0x%08llx type %u",
			 i, (unsigned long long)e820[i].addr,
			 (unsigned long long)e820[i].size, e820[i].type);

	if (kvm_ident_map_guest(&vm.kvmvm, vm.ram, vm.ram_size,
				LINUX_PAGE_TABLE_GPA) < 0) {
		log_error("%s", kvm_last_error());
		goto out_image;
	}

	if (vm_add_device(&vm, &serial_ops, &serial) < 0)
		goto out_image;
	serial_set_baud(&serial, 0);
	if (vm_add_device(&vm, &debugport_ops, &debugport) < 0)
		goto out_image;
	/*
	 * QEMU's debug console, distinct from the 0xE9 convention above. OVMF
	 * writes its DEBUG output here and has no other console until its own
	 * serial driver is dispatched, so this port is the only evidence that
	 * a firmware boot is making progress.
	 */
	if (vm_add_device(&vm, &debugcon_ops, &debugcon) < 0)
		goto out_image;

	/*
	 * The firmware we are not running would have left a PCI bus behind.
	 * Linux probes it and copes with an empty one, but an absent host
	 * bridge means every config access reads 0xFF, which the kernel already
	 * handles -- so the bridge is optional and stays out of the way unless
	 * a device is actually attached to it.
	 */
	pci_host_init(&pci);
	if (vm_add_device(&vm, &pci_host_ops, &pci) < 0)
		goto out_image;
	vm.pci = &pci;

	/*
	 * The interrupt controller and the timer are already up: vm_init()
	 * creates them, because KVM_CREATE_IRQCHIP must precede the first vCPU
	 * and vm_init() is where the vCPU is made. Linux programs the PIT for
	 * its timekeeping and waits for the IRQ through the PIC inside the
	 * first second of boot; without them it prints nothing at all after the
	 * decompressor.
	 */
	if (!vm_has_irqchip(&vm)) {
		log_error("no irqchip: the guest cannot keep time");
		goto out_image;
	}

	if (kvm_vcpu_set_cpuid(&vm.kvm, &vm.vcpu, 32) < 0) {
		log_error("%s", kvm_last_error());
		goto out_image;
	}

	/*
	 * The 64-bit entry point: the payload's start plus 0x200. That offset
	 * is fixed by the protocol (the legacy BIOS entry is at +0, the 64-bit
	 * one at +0x200) and is not something the header can change.
	 */
	if (vm_setup_long_mode(&vm, (uint64_t)k.load_addr + 0x200,
			       LINUX_BOOT_PARAMS_GPA, LINUX_PAGE_TABLE_GPA,
			       LINUX_GDT_GPA) < 0)
		goto out_image;

	if (vm_run(&vm) < 0)
		goto out_image;

	rc = VMMON_OK;
out_image:
	image_free(image, image_len);
	if (initrd_data != NULL)
		image_free(initrd_data, initrd_len);
out_vm:
	vm_destroy(&vm);
	return rc;
}

static int run_guest(const char *path, const char *disk, int verbose,
		     const char *keys, unsigned baud,
		     const char *fw_code, const char *fw_vars,
		     uint64_t mem_mb, int no_window)
{
	struct vm vm;
	struct serial_dev serial;
	struct debugport_dev debugport;
	struct debugcon_dev debugcon;
	struct fwcfg_dev fwcfg;
	struct firmware fw;
	struct pci_host pci;
	struct virtio_blk blk;
	struct pci_device blk_pci;
	struct ahci_dev ahci;
	struct pci_device ahci_pci;
	struct virtio_input kbd;
	struct i8042_dev i8042;
	struct pci_device kbd_pci;
	void *image = NULL;
	size_t image_len = 0;
	void *boot = NULL;
	size_t boot_len = 0;
	int rc = VMMON_ERUNTIME;

	memset(&fw, 0, sizeof(fw));
	/*
	 * In firmware mode there is no guest image: the CPU resets into the ROM
	 * and the firmware itself decides what to boot. -g still has to name
	 * something because every payload path checks it, so main() points it at
	 * the CODE file and it is simply not read here.
	 */
	if (fw_code == NULL && image_load_file(path, &image, &image_len) < 0)
		return VMMON_ERUNTIME;

	/* -d means "boot this image"; the guest file only supplies the entry
	 * stub in that case (and is usually the same file). */
	if (disk != NULL) {
		if (image_load_file(disk, &boot, &boot_len) < 0)
			goto out_image;
		if (check_boot_image(disk, boot, boot_len) < 0) {
			rc = VMMON_ERUNTIME;
			goto out_boot;
		}
	}

	if (vm_init(&vm) < 0)
		goto out_image;

	/*
	 * -vv prints one line per I/O exit: invaluable when a guest writes
	 * nothing and you need to know whether it ran at all.
	 */
	vm.io_log_level = verbose >= 2 ? LOG_DEBUG : LOG_TRACE;

	/*
	 * Firmware needs a memory size it can work in, and the default (2 MiB)
	 * is not one: OVMF's PEI phase places its temporary RAM at 0x8F00000 and
	 * writes there before it has discovered any memory at all. RAM is one
	 * contiguous region from zero, so -m has to cover wherever the firmware
	 * decided to put itself -- there is no hole to fill.
	 */
	if (mem_mb > 0 && vm_set_ram_size(&vm, mem_mb * 1024ULL * 1024ULL) < 0)
		goto out_vm;
	if (vm_allocate_ram(&vm) < 0)
		goto out_vm;

	if (vm_add_device(&vm, &serial_ops, &serial) < 0)
		goto out_vm;
	/*
	 * The line rate is a property of the wire the VMM pretends to have, so it
	 * is a host-side knob: a driver may not ask for it and a device must not
	 * invent one. Left at 0 the transmitter is instantaneous.
	 */
	serial_set_baud(&serial, baud);
	if (vm_add_device(&vm, &debugport_ops, &debugport) < 0)
		goto out_vm;
	if (vm_add_device(&vm, &debugcon_ops, &debugcon) < 0)
		goto out_vm;

	/*
	 * fw_cfg exists for the firmware's sake, but it is registered in every
	 * mode: the files it serves are built from this VM's RAM size, so
	 * registering it here rather than inside the firmware branch means a
	 * guest cannot see two different answers to "how much memory is there".
	 * The tables are filled in once the RAM size is known and before the
	 * first instruction runs.
	 *
	 * `ncpu` is the number of processors this VM describes, and it is the
	 * one place that number lives. It reaches the guest by two routes:
	 * FW_CFG_NB_CPUS, which OVMF reads to size the firmware's own tables,
	 * and the Local APIC entries of the ACPI MADT, which an OS reads. A
	 * single hardcoded literal in each call site is how those two come to
	 * disagree -- a firmware that believes in one CPU and a MADT that
	 * describes four is not a cosmetic mismatch: the OS brings up three
	 * processors that never run, or ignores three that do.
	 */
	{
		const unsigned ncpu = 1;   /* the VMM drives a single vCPU */

		fwcfg_init(&fwcfg, (uint64_t)vm.ram_size, ncpu);
		if (vm_add_device(&vm, &fwcfg_ops, &fwcfg) < 0)
			goto out_vm;
		if (fwcfg_add_default_files(&fwcfg) < 0)
			goto out_vm;
		/*
		 * The ACPI tables have to be in memory as well as in fw_cfg: the
		 * RSDP carries a guest-physical address, so OVMF installing it is
		 * only useful if the tables are actually at that address.
		 */
		if (acpi_place_in_ram(vm.ram, vm.ram_size, ncpu) < 0)
			goto out_vm;
	}

	/*
	 * The host bridge must exist before the disk, or a guest scanning the
	 * bus finds nothing and never looks again. The virtio function sits in
	 * slot 4: any free slot works, and slot 0 is best left to a future
	 * chipset/host-bridge function.
	 */
	pci_host_init(&pci);
	if (vm_add_device(&vm, &pci_host_ops, &pci) < 0)
		goto out_vm;

	if (boot != NULL) {
		/* The disk backing store is the very image the guest entered:
		 * one file, one truth, and the MBR can read its own payload
		 * back through the device instead of the VMM pre-staging it. */
		virtio_blk_init(&blk, boot, boot_len);
		virtio_blk_pci_device(&blk, &blk_pci);
		if (pci_host_add(&pci, 4, &blk_pci) < 0)
			goto out_vm;
		if (vm_add_device(&vm, &virtio_blk_ops, &blk) < 0)
			goto out_vm;
		/* BAR0 carries the registers, and the bridge must know which
		 * device answers for it once the guest assigns the BAR. */
		blk_pci.mmio_ops = (struct device_ops *)&virtio_blk_ops;
		blk_pci.mmio_data = &blk;
		blk_pci.mmio_bar = 0;
		vm.pci = &pci;

		/*
		 * Firmware mode gets the same image twice, on purpose, through
		 * two different interfaces:
		 *
		 *   slot 4, virtio-blk  -- what the VMM's own boot images use,
		 *                          and what milestone 12e/12f scan for.
		 *   slot 6, AHCI        -- what a real OS uses. Windows 11 and
		 *                          every UEFI ship an AHCI driver; neither
		 *                          ships a virtio-blk one, and a driver we
		 *                          cannot supply is a disk that does not
		 *                          exist as far as the guest is concerned.
		 *
		 * One backing store, two front doors: the bytes are the same, so
		 * the two paths cannot disagree about what is on the disk.
		 */
		if (fw_code != NULL) {
			ahci_init(&ahci, boot, boot_len, 0);
			ahci_pci_device(&ahci, &ahci_pci);
			if (pci_host_add(&pci, 6, &ahci_pci) < 0)
				goto out_vm;
			if (vm_add_device(&vm, &ahci_ops, &ahci) < 0)
				goto out_vm;
			log_info("ahci: disk at 00:06.0, BAR5 = ABAR");
		}
	}

	/*
	 * The keyboard goes in slot 5, next to the disk in slot 4. Two virtio
	 * functions on one bridge is the point: each has its own BAR, its own
	 * capability chain and its own ring, and neither may assume the other's
	 * address.
	 */
	virtio_input_init(&kbd);
	virtio_input_pci_device(&kbd, &kbd_pci);
	if (pci_host_add(&pci, 5, &kbd_pci) < 0)
		goto out_vm;
	if (vm_add_device(&vm, &virtio_input_ops, &kbd) < 0)
		goto out_vm;
	kbd_pci.mmio_ops = (struct device_ops *)&virtio_input_ops;
	kbd_pci.mmio_data = &kbd;
	kbd_pci.mmio_bar = 0;

	/*
	 * The PS/2 keyboard controller, ports 0x60/0x64.
	 *
	 * Registered unconditionally and before any guest code runs: a firmware
	 * looks for it during its own early keyboard init, and by the time DXE
	 * reaches the boot menu the controller must already be answering. It is
	 * not a PCI function and has no driver load step, which is the entire
	 * reason the boot menu needs it -- the virtio keyboard below is only
	 * reachable once a guest driver is running.
	 */
	i8042_init(&i8042);
	if (vm_add_device(&vm, &i8042_ops, &i8042) < 0)
		goto out_vm;

	/* Scripted keystrokes: a VMM has no keyboard of its own, so the test
	 * harness (and `--keys`) is the typist. */
	if (keys != NULL) {
		/*
		 * `--keys` types into both keyboards.
		 *
		 * They are not alternatives: a firmware boot menu is driven by
		 * the PS/2 controller, while a guest with a virtio driver uses
		 * the PCI function, and the same script should drive whichever
		 * one is listening. Feeding both costs nothing when one of them
		 * has no reader -- the bytes queue and are never read.
		 *
		 * A character is also turned into a make/break scan code pair,
		 * so the guest sees a complete keystroke rather than a key that
		 * never comes back up.
		 */
		/*
		 * The virtio keyboard is fed here and now: its queue is a ring
		 * the guest drains at its leisure, and a byte nobody reads costs
		 * nothing. The PS/2 controller is not fed here (see
		 * struct i8042_typist): a byte sitting in its buffer at boot is
		 * typeahead that corrupts the firmware's own self-test reads.
		 */
		for (const char *k = keys; *k; k++)
			if (virtio_input_feed(&kbd, *k) < 0)
				log_debug("keys: '%c' has no virtio key code",
					  *k);
		if (i8042_typist_set(&i8042, keys) < 0)
			log_debug("keys: empty PS/2 script");
	}

	/*
	 * Milestone 12: a firmware boot. The ROM window is registered before the
	 * first instruction runs, because the reset vector lives inside it and
	 * the very first fetch is what proves the window is where it claims to
	 * be. Nothing is staged at 0x7C00 in this mode: firmware builds its own
	 * memory map (from fw_cfg, once that exists) and its own entry state.
	 */
	if (fw_code != NULL) {
		/*
		 * The disk, before the ROM runs. Firmware's whole job here is to
		 * find a bootable device; with nothing on the bus there is
		 * nothing to find, and "no boot device" is what the shell will
		 * say after a boot that looked otherwise healthy.
		 *
		 * The device is attached above, in the same slot 4 with the same
		 * virtio-blk function the disk boot path uses, so firmware and a
		 * driver see one device rather than two that could drift. This
		 * branch runs after that, and attaching a second time is how the
		 * two paths made the bridge reject slot 4 as occupied.
		 */
		if (boot != NULL)
			log_info("firmware: boot disk at 00:04.0 (virtio-blk) "
				 "and 00:06.0 (AHCI), %zu bytes",
				 boot_len);
		/*
		 * The interrupt hardware was created with the VM (see
		 * vm_init()); it exists before the first instruction. UEFI's PEI
		 * phase programs the 8254 to measure the CPU, builds its
		 * interrupt routing through the IOAPIC, and reads the local
		 * APIC's spurious-vector register to learn that an APIC exists.
		 * None of these is optional and none is capability negotiated:
		 * a firmware boot that finds no PIC does not say so, it waits
		 * for a timer tick that never arrives.
		 */
		if (!vm_has_irqchip(&vm)) {
			log_error("no irqchip: the firmware will hang waiting "
				  "for a timer");
			goto out_vm;
		}
		if (firmware_load(&fw, fw_code, fw_vars) < 0)
			goto out_vm;
		/*
		 * CPUID, for the firmware's sake as much as a kernel's.
		 *
		 * There is no default: a vCPU that never receives
		 * KVM_SET_CPUID2 answers zero to every leaf, and a firmware
		 * that cannot identify its CPU cannot decide what its own
		 * code may assume. OVMF reads the vendor string, the
		 * long-mode bit and the extended-leaf maximum before it
		 * does anything else, and with all three zero it takes
		 * paths meant for a machine without those features.
		 *
		 * The 32-bit address width is what the identity map this
		 * VMM builds actually covers, so the firmware is told a
		 * number it can stay inside.
		 */
		if (kvm_vcpu_set_cpuid(&vm.kvm, &vm.vcpu, 32) < 0) {
			log_error("%s", kvm_last_error());
			goto out_firmware;
		}
		if (!firmware_reset_vector_ok(&fw))
			goto out_firmware;
		/* Two slots: VARS writable, CODE read-only. See firmware.h for why
		 * the split cannot be one region. */
		if (firmware_map(&fw, vm_kvm(&vm), VM_FW_VARS_SLOT,
				 VM_FW_CODE_SLOT) < 0) {
			log_error("%s", kvm_last_error());
			goto out_firmware;
		}
		if (vm_setup_reset_state(&vm) < 0)
			goto out_firmware;
		if (vm_run(&vm) < 0)
			goto out_firmware;
		/* The variable store is only worth anything if it outlives the
		 * boot that wrote it. */
		if (firmware_sync_vars(&fw) < 0)
			goto out_firmware;
		rc = VMMON_OK;
		goto out_firmware;
	}

	/* Milestone 7: only the MBR sector is mapped at 0x7C00. The payload is
	 * not copied here any more -- the MBR reads it off the disk device into
	 * low memory -- so the first sector is all the loader needs, and the
	 * 0x7C00 page keeps looking like a boot sector and nothing more. */
	if (boot != NULL) {
		size_t mbr_len = boot_len < VM_BOOT_SECTOR_SIZE ?
				 boot_len : VM_BOOT_SECTOR_SIZE;

		if (vm_stage_boot_image(&vm, boot, boot_len) < 0)
			goto out_vm;
		if (vm_load_image(&vm, boot, mbr_len, VM_ENTRY_ADDR) < 0)
			goto out_vm;
	} else if (vm_load_image(&vm, image, image_len, VM_ENTRY_ADDR) < 0) {
		goto out_vm;
	}

	/* The guest discovers RAM through this map, not by probing, so it has to
	 * be in place before the first instruction runs. It is built after the
	 * image is staged so the reserved window can be described. */
	if (vm_build_bootinfo(&vm, boot != NULL ? (uint32_t)boot_len : 0) < 0)
		goto out_vm;

	/* 0000:7C00 -- the classic MBR load address, so payloads can be written
	 * as if they were boot sectors even though we do not emulate a BIOS. */
	if (vm_setup_real_mode(&vm, 0x0000, VM_ENTRY_ADDR) < 0)
		goto out_vm;

	/*
	 * Host input comes up just before the guest runs and goes down right
	 * after. Starting it earlier would open a window over a VMM that is
	 * still about to fail its own setup, which looks like the window
	 * caused the failure.
	 */
	if (vm_hostinput_start(&vm, !no_window) < 0) {
		log_warn("host input unavailable, continuing without it");
	} else {
		if (vm_run(&vm) < 0) {
			vm_hostinput_stop(&vm);
			goto out_vm;
		}
		vm_hostinput_stop(&vm);
	}

	rc = VMMON_OK;
out_firmware:
	firmware_close(&fw);
out_vm:
	vm_destroy(&vm);
out_boot:
	if (boot != NULL)
		image_free(boot, boot_len);
out_image:
	image_free(image, image_len);
	return rc;
}

int main(int argc, char **argv)
{
	const char *guest = NULL;
	const char *disk = NULL;
	const char *keys = NULL;
	int no_window = 0;
	const char *kernel = NULL;
	const char *initrd = NULL;
	const char *append = NULL;
	const char *fw_code = NULL;
	const char *fw_vars = NULL;
	uint64_t mem_mb = 0;   /* 0 = the path's own default */
	unsigned baud = 0;
	int verbose = 0;
	int quiet = 0;

	for (int i = 1; i < argc; i++) {
		const char *arg = argv[i];

		if (strcmp(arg, "-h") == 0 || strcmp(arg, "--help") == 0) {
			usage(stdout, argv[0]);
			return VMMON_OK;
		}
		if (strcmp(arg, "-V") == 0 || strcmp(arg, "--version") == 0) {
			print_version();
			return VMMON_OK;
		}
		if (strcmp(arg, "-q") == 0 || strcmp(arg, "--quiet") == 0) {
			quiet = 1;
			continue;
		}
		if (strcmp(arg, "-v") == 0 || strcmp(arg, "--verbose") == 0) {
			verbose++;
			continue;
		}
		if (strcmp(arg, "-g") == 0 || strcmp(arg, "--guest") == 0) {
			if (i + 1 >= argc) {
				log_error("%s needs a path", arg);
				return VMMON_EUSAGE;
			}
			guest = argv[++i];
			continue;
		}
		if (strncmp(arg, "--guest=", 8) == 0) {
			guest = arg + 8;
			continue;
		}
		if (strcmp(arg, "-K") == 0 || strcmp(arg, "--kernel") == 0) {
			if (i + 1 >= argc) {
				log_error("%s needs a path", arg);
				return VMMON_EUSAGE;
			}
			kernel = argv[++i];
			continue;
		}
		if (strncmp(arg, "--kernel=", 9) == 0) {
			kernel = arg + 9;
			continue;
		}
		if (strcmp(arg, "-f") == 0 || strcmp(arg, "--firmware") == 0) {
			if (i + 1 >= argc) {
				log_error("%s needs a path", arg);
				return VMMON_EUSAGE;
			}
			fw_code = argv[++i];
			continue;
		}
		if (strncmp(arg, "--firmware=", 11) == 0) {
			fw_code = arg + 11;
			continue;
		}
		if (strcmp(arg, "--vars") == 0) {
			if (i + 1 >= argc) {
				log_error("%s needs a path", arg);
				return VMMON_EUSAGE;
			}
			fw_vars = argv[++i];
			continue;
		}
		if (strncmp(arg, "--vars=", 7) == 0) {
			fw_vars = arg + 7;
			continue;
		}
		if (strcmp(arg, "-i") == 0 || strcmp(arg, "--initrd") == 0) {
			if (i + 1 >= argc) {
				log_error("%s needs a path", arg);
				return VMMON_EUSAGE;
			}
			initrd = argv[++i];
			continue;
		}
		if (strncmp(arg, "--initrd=", 9) == 0) {
			initrd = arg + 9;
			continue;
		}
		if (strcmp(arg, "-a") == 0 || strcmp(arg, "--append") == 0) {
			if (i + 1 >= argc) {
				log_error("%s needs a command line", arg);
				return VMMON_EUSAGE;
			}
			append = argv[++i];
			continue;
		}
		if (strncmp(arg, "--append=", 9) == 0) {
			append = arg + 9;
			continue;
		}
		if (strcmp(arg, "-m") == 0 || strcmp(arg, "--mem") == 0) {
			if (i + 1 >= argc) {
				log_error("%s needs a size in MiB", arg);
				return VMMON_EUSAGE;
			}
			mem_mb = strtoull(argv[++i], NULL, 10);
			continue;
		}
		if (strncmp(arg, "--mem=", 6) == 0) {
			mem_mb = strtoull(arg + 6, NULL, 10);
			continue;
		}
		if (strcmp(arg, "-d") == 0 || strcmp(arg, "--disk") == 0) {
			if (i + 1 >= argc) {
				log_error("%s needs a path", arg);
				return VMMON_EUSAGE;
			}
			disk = argv[++i];
			continue;
		}
		if (strncmp(arg, "--disk=", 7) == 0) {
			disk = arg + 7;
			continue;
		}
		if (strcmp(arg, "-k") == 0 || strcmp(arg, "--keys") == 0) {
			if (i + 1 >= argc) {
				log_error("%s needs a string of keys", arg);
				return VMMON_EUSAGE;
			}
			keys = argv[++i];
			continue;
		}
		if (strncmp(arg, "--keys=", 7) == 0) {
			keys = arg + 7;
			continue;
		}
		if (strcmp(arg, "--no-window") == 0) {
			no_window = 1;
			continue;
		}
		if (strcmp(arg, "-b") == 0 || strcmp(arg, "--baud") == 0) {
			if (i + 1 >= argc) {
				log_error("%s needs a line rate", arg);
				return VMMON_EUSAGE;
			}
			baud = (unsigned)strtoul(argv[++i], NULL, 10);
			continue;
		}
		if (strncmp(arg, "--baud=", 7) == 0) {
			baud = (unsigned)strtoul(arg + 7, NULL, 10);
			continue;
		}
		if (arg[0] == '-' && arg[1] == 'v') {
			int ok = 1;
			for (const char *p = arg + 1; *p; p++)
				if (*p != 'v')
					ok = 0;
			if (ok) {
				verbose += (int)strlen(arg) - 1;
				continue;
			}
		}
		if (strcmp(arg, "--") == 0)
			break;

		log_error("unknown argument: %s", arg);
		usage(stderr, argv[0]);
		return VMMON_EUSAGE;
	}

	if (quiet)
		log_set_level(LOG_ERROR);
	else
		log_set_level(LOG_INFO + verbose);

	/* -d alone still needs an entry stub: the MBR of the very same image. */
	if (guest == NULL && disk != NULL)
		guest = disk;

	/* A bzImage is not a boot sector: it gets its own path through the
	 * boot protocol, not the real-mode entry. */
	if (kernel != NULL) {
		if (guest != NULL || disk != NULL) {
			log_error("--kernel boots a bzImage and takes no "
				  "-g/-d; they are different boot paths");
			return VMMON_EUSAGE;
		}
		if (mem_mb == 0)
			mem_mb = 128;
		if (mem_mb < 16 || mem_mb > 1024) {
			log_error("--mem must be between 16 and 1024 MiB "
				  "(got %llu)", (unsigned long long)mem_mb);
			return VMMON_EUSAGE;
		}
		return run_linux(kernel, initrd, append != NULL ? append :
				 LINUX_DEFAULT_CMDLINE, mem_mb, verbose);
	}

	if (initrd != NULL) {
		log_error("--initrd only means something with --kernel");
		return VMMON_EUSAGE;
	}

	/* Firmware mode runs the ROM instead of a payload, so -g has only to
	 * name something; the CODE file is what is actually executing. This
	 * has to be resolved before the "nothing to run" check, or every
	 * firmware boot is rejected as an empty command line. */
	if (fw_code != NULL && guest == NULL)
		guest = fw_code;

	if (guest == NULL) {
		log_info("%s %s (milestone %d) - no guest given, nothing to run",
			 VMMON_NAME, VMMON_VERSION, VMMON_MILESTONE);
		log_info("try: %s -g build/guest/hello.bin", argv[0]);
		return VMMON_OK;
	}

	/*
	 * Firmware mode boots the ROM instead of a payload, so -g only has to
	 * supply the non-NULL path every payload path checks for. The CODE file
	 * is the natural choice: it is the thing being executed.
	 */
	if (fw_code != NULL && guest == NULL)
		guest = fw_code;
	if (fw_code == NULL && fw_vars != NULL) {
		log_error("--vars needs --firmware");
		return VMMON_EUSAGE;
	}
	return run_guest(guest, disk, verbose, keys, baud, fw_code, fw_vars,
			 mem_mb, no_window);
}
