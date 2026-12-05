/*
 * tests/kvm_order_test.c - the two ordering rules of the interrupt hardware.
 *
 * KVM does not care about ordering for its own sake. It cares because of what
 * the order *does*:
 *
 *   KVM_CREATE_IRQCHIP must precede the first vCPU. The kernel rejects it
 *   afterwards with -EINVAL. Older kernels accepted it and gave the vCPU no
 *   local APIC, so a VMM with the order backwards worked until it met a kernel
 *   that had learned to complain.
 *
 *   KVM_CREATE_PIT2 requires an in-kernel PIC, because the PIT's interrupt has
 *   nowhere to go without one. A PIT created first is a timer whose ticks are
 *   delivered to nobody.
 *
 * Both are cheap to get wrong and impossible to see from the guest: a firmware
 * or kernel that finds no timer does not report "no timer", it waits. So the
 * rules are asserted here, against whatever /dev/kvm is present -- the real one
 * in CI on a KVM host, the shim in this environment, which implements the same
 * two refusals for exactly this reason.
 *
 * This test deliberately does not use the VMM's own helpers. It is checking the
 * environment the VMM is written against, not the VMM.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <linux/kvm.h>

static int checks;
static int failures;

static void check(int cond, const char *what)
{
	checks++;
	if (!cond) {
		failures++;
		printf("FAIL  %s\n", what);
	}
}

/* A whole VM whose vCPU exists before the irqchip is asked for. */
static void test_irqchip_after_vcpu(void)
{
	int sys, vm, r;

	sys = open("/dev/kvm", O_RDWR);
	if (sys < 0) {
		printf("SKIP  no /dev/kvm\n");
		return;
	}
	vm = ioctl(sys, KVM_CREATE_VM, 0);
	if (vm < 0) {
		printf("SKIP  KVM_CREATE_VM failed\n");
		close(sys);
		return;
	}
	if (ioctl(vm, KVM_CREATE_VCPU, 0) < 0) {
		printf("SKIP  KVM_CREATE_VCPU failed\n");
		close(vm);
		close(sys);
		return;
	}
	errno = 0;
	r = ioctl(vm, KVM_CREATE_IRQCHIP, 0);
	check(r < 0 && errno == EINVAL,
	      "KVM_CREATE_IRQCHIP after a vCPU is refused with EINVAL");
	close(vm);
	close(sys);
}

/* A PIT with no in-kernel PIC to deliver to. */
static void test_pit_before_irqchip(void)
{
	struct kvm_pit_config cfg;
	int sys, vm, r;

	sys = open("/dev/kvm", O_RDWR);
	if (sys < 0)
		return;
	vm = ioctl(sys, KVM_CREATE_VM, 0);
	if (vm < 0) {
		close(sys);
		return;
	}
	memset(&cfg, 0, sizeof(cfg));
	errno = 0;
	r = ioctl(vm, KVM_CREATE_PIT2, &cfg);
	/* The kernel's errno here is ENOENT on current kernels; anything that is
	 * a refusal is acceptable, because the point is "it does not silently
	 * succeed". */
	check(r < 0, "KVM_CREATE_PIT2 without an irqchip is refused");
	close(vm);
	close(sys);
}

/* The order that works: irqchip, then vCPU, then PIT. */
static void test_correct_order(void)
{
	struct kvm_pit_config cfg;
	int sys, vm, vcpu, r;

	sys = open("/dev/kvm", O_RDWR);
	if (sys < 0)
		return;
	vm = ioctl(sys, KVM_CREATE_VM, 0);
	if (vm < 0) {
		close(sys);
		return;
	}
	r = ioctl(vm, KVM_CREATE_IRQCHIP, 0);
	/* No capability, no interrupt controller: the rest of this is moot and
	 * the VMM reports it as a hard failure of its own. */
	if (r < 0) {
		printf("SKIP  no in-kernel irqchip here\n");
		close(vm);
		close(sys);
		return;
	}
	check(1, "KVM_CREATE_IRQCHIP before any vCPU succeeds");

	vcpu = ioctl(vm, KVM_CREATE_VCPU, 0);
	check(vcpu >= 0, "KVM_CREATE_VCPU after the irqchip succeeds");

	memset(&cfg, 0, sizeof(cfg));
	errno = 0;
	r = ioctl(vm, KVM_CREATE_PIT2, &cfg);
	check(r == 0, "KVM_CREATE_PIT2 after the irqchip succeeds");

	if (vcpu >= 0)
		close(vcpu);
	close(vm);
	close(sys);
}

int main(void)
{
	test_irqchip_after_vcpu();
	test_pit_before_irqchip();
	test_correct_order();

	printf("kvm_order: %d checks, %d failure(s)\n", checks, failures);
	return failures == 0 ? 0 : 1;
}
