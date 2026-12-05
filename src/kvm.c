/*
 * kvm.c - every KVM ioctl in the project goes through this file.
 *
 * Design decisions:
 *   * fd fields are initialised to -1 by the *_init helpers so close paths are
 *     safe to call on a half-built VM (error handling stays linear).
 *   * kvm_last_error() returns a static string because these are all
 *     "cannot continue" errors: we log once and unwind, we do not race.
 *   * kvm_run is mmap'd before KVM_SET_USER_MEMORY_REGION, as required by the
 *     kernel (the run page is what carries the memory-region pointers out).
 *   * No-ops on non-x86 are rejected at compile time: this VMM is x86-64 only.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include "kvm.h"
#include "log.h"

#ifndef __x86_64__
#error "vmmon targets x86-64 KVM only"
#endif

#define KVM_DEVICE "/dev/kvm"

static char g_last_error[256] = "no error";

static void set_error(const char *what)
{
	snprintf(g_last_error, sizeof(g_last_error), "%s: %s", what,
		 strerror(errno));
}

const char *kvm_last_error(void)
{
	return g_last_error;
}

static int kvm_ioctl(int fd, unsigned long req, void *arg, const char *what)
{
	if (ioctl(fd, req, arg) < 0) {
		set_error(what);
		return -1;
	}
	return 0;
}

int kvm_system_open(struct kvm_system *sys)
{
	int version;

	if (sys == NULL)
		return -1;

	sys->fd = -1;
	sys->api_version = 0;

	sys->fd = open(KVM_DEVICE, O_RDWR | O_CLOEXEC);
	if (sys->fd < 0) {
		set_error("open " KVM_DEVICE);
		return -1;
	}

	version = ioctl(sys->fd, KVM_GET_API_VERSION, 0);
	if (version < 0) {
		set_error("KVM_GET_API_VERSION");
		kvm_system_close(sys);
		return -1;
	}

	/*
	 * A mismatched API version means headers and driver disagree. Refusing to
	 * run is deliberate: an unknown ABI corrupts guests silently.
	 */
	if (version != KVM_API_VERSION) {
		snprintf(g_last_error, sizeof(g_last_error),
			 "KVM API version %d, headers expect %d (install matching "
			 "linux-headers)", version, KVM_API_VERSION);
		kvm_system_close(sys);
		return -1;
	}

	sys->api_version = version;
	log_debug("kvm: API version %d OK", version);
	return 0;
}

void kvm_system_close(struct kvm_system *sys)
{
	if (sys != NULL && sys->fd >= 0) {
		close(sys->fd);
		sys->fd = -1;
	}
}

int kvm_vm_create(struct kvm_system *sys, struct kvm_vm *vm)
{
	if (sys == NULL || vm == NULL || sys->fd < 0)
		return -1;

	vm->fd = -1;
	vm->api_version = sys->api_version;

	vm->fd = ioctl(sys->fd, KVM_CREATE_VM, 0);
	if (vm->fd < 0) {
		set_error("KVM_CREATE_VM");
		return -1;
	}
	log_debug("kvm: VM created (fd %d)", vm->fd);
	return 0;
}

void kvm_vm_close(struct kvm_vm *vm)
{
	if (vm != NULL && vm->fd >= 0) {
		close(vm->fd);
		vm->fd = -1;
	}
}

int kvm_vm_create_vcpu(struct kvm_vm *vm, int id, struct kvm_vcpu *vcpu)
{
	if (vm == NULL || vcpu == NULL || vm->fd < 0)
		return -1;

	vcpu->fd = -1;
	vcpu->run = NULL;
	vcpu->mmap_size = 0;
	vcpu->id = id;

	vcpu->fd = ioctl(vm->fd, KVM_CREATE_VCPU, (unsigned long)id);
	if (vcpu->fd < 0) {
		set_error("KVM_CREATE_VCPU");
		return -1;
	}
	log_debug("kvm: vCPU %d created (fd %d)", id, vcpu->fd);
	return 0;
}

void kvm_vcpu_close(struct kvm_vcpu *vcpu)
{
	if (vcpu == NULL)
		return;
	kvm_vcpu_run_unmap(vcpu);
	if (vcpu->fd >= 0) {
		close(vcpu->fd);
		vcpu->fd = -1;
	}
}

int kvm_vcpu_run_map(struct kvm_vcpu *vcpu)
{
	int size;

	if (vcpu == NULL || vcpu->fd < 0)
		return -1;

	size = ioctl(vcpu->fd, KVM_GET_VCPU_MMAP_SIZE, 0);
	if (size <= 0) {
		set_error("KVM_GET_VCPU_MMAP_SIZE");
		return -1;
	}

	vcpu->mmap_size = (unsigned)size;
	vcpu->run = mmap(NULL, (size_t)size, PROT_READ | PROT_WRITE,
			 MAP_SHARED, vcpu->fd, 0);
	if (vcpu->run == MAP_FAILED) {
		vcpu->run = NULL;
		set_error("mmap(kvm_run)");
		return -1;
	}
	log_debug("kvm: kvm_run mapped at %p (%u bytes)", (void *)vcpu->run,
		  vcpu->mmap_size);
	return 0;
}

void kvm_vcpu_run_unmap(struct kvm_vcpu *vcpu)
{
	if (vcpu != NULL && vcpu->run != NULL) {
		munmap(vcpu->run, vcpu->mmap_size);
		vcpu->run = NULL;
	}
}

int kvm_vm_set_memory(struct kvm_vm *vm, unsigned slot,
		      uint64_t guest_phys, kvm_userspace_mem_t host,
		      uint64_t size, uint32_t flags)
{
	struct kvm_userspace_memory_region region;

	if (vm == NULL || vm->fd < 0 || host == NULL || size == 0)
		return -1;

	memset(&region, 0, sizeof(region));
	region.slot = slot;
	region.flags = flags;
	region.guest_phys_addr = guest_phys;
	region.memory_size = size;
	region.userspace_addr = (uint64_t)(uintptr_t)host;

	if (kvm_ioctl(vm->fd, KVM_SET_USER_MEMORY_REGION, &region,
		      "KVM_SET_USER_MEMORY_REGION") < 0)
		return -1;

	log_debug("kvm: %llu KiB registered at guest phys 0x%llx (slot %u)",
		  (unsigned long long)(size / 1024),
		  (unsigned long long)guest_phys, slot);
	return 0;
}

int kvm_vcpu_get_regs(struct kvm_vcpu *vcpu, struct kvm_regs *regs)
{
	if (vcpu == NULL || vcpu->fd < 0 || regs == NULL)
		return -1;
	return kvm_ioctl(vcpu->fd, KVM_GET_REGS, regs, "KVM_GET_REGS");
}

int kvm_vcpu_set_regs(struct kvm_vcpu *vcpu, const struct kvm_regs *regs)
{
	if (vcpu == NULL || vcpu->fd < 0 || regs == NULL)
		return -1;
	return kvm_ioctl(vcpu->fd, KVM_SET_REGS, (void *)regs, "KVM_SET_REGS");
}

int kvm_vcpu_get_sregs(struct kvm_vcpu *vcpu, struct kvm_sregs *sregs)
{
	if (vcpu == NULL || vcpu->fd < 0 || sregs == NULL)
		return -1;
	return kvm_ioctl(vcpu->fd, KVM_GET_SREGS, sregs, "KVM_GET_SREGS");
}

int kvm_vcpu_set_sregs(struct kvm_vcpu *vcpu, const struct kvm_sregs *sregs)
{
	if (vcpu == NULL || vcpu->fd < 0 || sregs == NULL)
		return -1;
	return kvm_ioctl(vcpu->fd, KVM_SET_SREGS, (void *)sregs, "KVM_SET_SREGS");
}

int kvm_vcpu_run(struct kvm_vcpu *vcpu)
{
	if (vcpu == NULL || vcpu->fd < 0 || vcpu->run == NULL)
		return -1;
	return kvm_ioctl(vcpu->fd, KVM_RUN, NULL, "KVM_RUN");
}
