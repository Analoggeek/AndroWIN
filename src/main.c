/*
 * main.c - CLI entry point.
 *
 * Milestone 0 scope: argument parsing, logging setup, version reporting.
 * Nothing here touches KVM yet, so the binary stays runnable on any host
 * (CI boxes usually have no /dev/kvm).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "log.h"
#include "vmmon.h"

static void usage(FILE *out, const char *argv0)
{
	fprintf(out,
		"usage: %s [options]\n"
		"\n"
		"options:\n"
		"  -h, --help            show this help and exit\n"
		"  -V, --version         print version and exit\n"
		"  -v, --verbose         increase log level (repeatable: -vv)\n"
		"  -q, --quiet           errors only\n"
		"\n"
		"milestone %d: CLI scaffolding only; no guest is started yet.\n",
		argv0, VMMON_MILESTONE);
}

static void print_version(void)
{
	printf("%s %s (milestone %d)\n",
	       VMMON_NAME, VMMON_VERSION, VMMON_MILESTONE);
}

int main(int argc, char **argv)
{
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
		if (arg[0] == '-' && arg[1] == 'v') {
			/* support bundled -vv / -vvv */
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

	log_debug("log level set to %d", log_get_level());
	log_info("%s %s (milestone %d) - nothing to run yet",
		 VMMON_NAME, VMMON_VERSION, VMMON_MILESTONE);

	return VMMON_OK;
}
