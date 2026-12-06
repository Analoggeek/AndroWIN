/*
 * vmmon - a minimal x86-64 virtual machine monitor (VMM) on Linux/KVM.
 *
 * Shared, dependency-free declarations. Anything that needs <linux/kvm.h>
 * lives in kvm.h only, so the CLI and device code stay testable without KVM.
 */
#ifndef VMMON_H
#define VMMON_H

#define VMMON_VERSION   "0.11.0"
#define VMMON_MILESTONE 11
#define VMMON_NAME      "vmmon"

/*
 * Exit codes. Kept stable so tests/run_tests.sh can assert on them and so the
 * CLI behaves like a normal Unix tool.
 */
enum vmmon_exit {
	VMMON_OK       = 0,  /* success                              */
	VMMON_ERUNTIME = 1,  /* runtime failure (KVM, guest, device) */
	VMMON_EUSAGE   = 2,  /* bad command line                     */
};

#endif /* VMMON_H */
