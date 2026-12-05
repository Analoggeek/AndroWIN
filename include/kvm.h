/*
 * kvm.h - thin wrapper over the KVM ioctl surface.
 *
 * Why a wrapper: <linux/kvm.h> is large and version-dependent. Keeping every
 * ioctl call behind this header means (a) only kvm.c needs the kernel headers,
 * (b) every ioctl gets its own error message, and (c) the rest of the VMM can
 * be reasoned about (and unit-tested) without a real /dev/kvm.
 *
 * Milestone 0: declarations only. Implementation lands in milestone 1 together
 * with its acceptance test.
 */
#ifndef VMMON_KVM_H
#define VMMON_KVM_H

#include <stdint.h>

/* Opaque handles so callers never touch raw fds by accident. */
struct kvm_system;   /* one per process: wraps /dev/kvm            */
struct kvm_vm;       /* one per guest                              */
struct kvm_vcpu;     /* one per virtual CPU                        */

int  kvm_system_open(struct kvm_system **out);
void kvm_system_close(struct kvm_system *sys);

/* Human-readable reason the last kvm.c call failed (never NULL). */
const char *kvm_last_error(void);

#endif /* VMMON_KVM_H */
