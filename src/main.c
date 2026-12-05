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

#include "bootimage.h"
#include "bootinfo.h"
#include "pci.h"
#include "debugport.h"
#include "image.h"
#include "log.h"
#include "serial.h"
#include "vm.h"
#include "virtio_blk.h"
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
		"  -k, --keys STRING     scripted keystrokes for the virtio keyboard\n"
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
		argv0, VMMON_MILESTONE);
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
static int run_guest(const char *path, const char *disk, int verbose,
		     const char *keys, unsigned baud)
{
	struct vm vm;
	struct serial_dev serial;
	struct debugport_dev debugport;
	struct pci_host pci;
	struct virtio_blk blk;
	struct pci_device blk_pci;
	struct virtio_input kbd;
	struct pci_device kbd_pci;
	void *image = NULL;
	size_t image_len = 0;
	void *boot = NULL;
	size_t boot_len = 0;
	int rc = VMMON_ERUNTIME;

	if (image_load_file(path, &image, &image_len) < 0)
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

	/* Scripted keystrokes: a VMM has no keyboard of its own, so the test
	 * harness (and `--keys`) is the typist. */
	if (keys != NULL) {
		for (const char *k = keys; *k; k++) {
			if (virtio_input_feed(&kbd, *k) < 0)
				log_warn("keys: '%c' is not in the key map, "
					 "ignored", *k);
		}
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

	if (vm_run(&vm) < 0)
		goto out_vm;

	rc = VMMON_OK;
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

	if (guest == NULL) {
		log_info("%s %s (milestone %d) - no guest given, nothing to run",
			 VMMON_NAME, VMMON_VERSION, VMMON_MILESTONE);
		log_info("try: %s -g build/guest/hello.bin", argv[0]);
		return VMMON_OK;
	}

	return run_guest(guest, disk, verbose, keys, baud);
}
