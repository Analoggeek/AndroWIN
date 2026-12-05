/*
 * main.c - CLI entry point.
 *
 * Milestone 1: -g <flat binary> loads the guest, sets up real mode and runs it.
 * Without -g the binary still builds and runs on hosts with no /dev/kvm, which
 * keeps `make test` usable in CI containers.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "debugport.h"
#include "image.h"
#include "log.h"
#include "serial.h"
#include "vm.h"
#include "vmmon.h"

static void usage(FILE *out, const char *argv0)
{
	fprintf(out,
		"usage: %s [-g guest.bin] [-v]... [-q]\n"
		"\n"
		"options:\n"
		"  -g, --guest PATH      flat 16-bit guest binary, loaded at 0000:7C00\n"
		"  -h, --help            show this help and exit\n"
		"  -V, --version         print version and exit\n"
		"  -v, --verbose         more logging (repeat: -vv shows I/O exits)\n"
		"  -q, --quiet           errors only\n"
		"\n"
		"guest binaries are COM1 (0x3F8) writers; the VMM prints those bytes\n"
		"to stdout. milestone %d.\n",
		argv0, VMMON_MILESTONE);
}

static void print_version(void)
{
	printf("%s %s (milestone %d)\n",
	       VMMON_NAME, VMMON_VERSION, VMMON_MILESTONE);
}

/* Returns 0 on success, or an exit code. */
static int run_guest(const char *path, int verbose)
{
	struct vm vm;
	struct serial_dev serial;
	struct debugport_dev debugport;
	void *image = NULL;
	size_t image_len = 0;
	int rc = VMMON_ERUNTIME;

	if (image_load_file(path, &image, &image_len) < 0)
		return VMMON_ERUNTIME;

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
	if (vm_add_device(&vm, &debugport_ops, &debugport) < 0)
		goto out_vm;

	/* The guest discovers RAM through this map, not by probing, so it has to
	 * be in place before the first instruction runs. */
	if (vm_build_bootinfo(&vm) < 0)
		goto out_vm;

	if (vm_load_image(&vm, image, image_len, VM_ENTRY_ADDR) < 0)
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
out_image:
	image_free(image, image_len);
	return rc;
}

int main(int argc, char **argv)
{
	const char *guest = NULL;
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

	if (guest == NULL) {
		log_info("%s %s (milestone %d) - no guest given, nothing to run",
			 VMMON_NAME, VMMON_VERSION, VMMON_MILESTONE);
		log_info("try: %s -g build/guest/hello.bin", argv[0]);
		return VMMON_OK;
	}

	return run_guest(guest, verbose);
}
