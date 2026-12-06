/*
 * kvmcheck - standalone KVM sanity check.
 *
 * Purpose: answer one question before writing any VMM code --
 * "does this host let me talk to KVM, and which API version do I get?"
 *
 * Why standalone and not part of src/:
 *   It has to be runnable and understandable on a broken host (no /dev/kvm,
 *   no permissions). Keeping it in tools/ means a failing check never needs
 *   the rest of the VMM to compile.
 *
 * Why compare instead of just printing:
 *   KVM_GET_API_VERSION returning something other than the header's
 *   KVM_API_VERSION means userspace headers and the kernel driver disagree.
 *   That must be a hard error, not a warning: silently running a VMM against
 *   an unknown ABI corrupts guests in ways that are very expensive to debug.
 *
 * Exit codes:
 *   0  KVM reachable and API version matches the headers
 *   1  KVM reachable but API version mismatch (headers vs. kernel)
 *   3  /dev/kvm missing
 *   4  permission denied
 *   5  ioctl failed for another reason
 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <sys/ioctl.h>

#include <linux/kvm.h>

enum {
	EXIT_OK        = 0,
	EXIT_MISMATCH  = 1,
	EXIT_NODEV     = 3,
	EXIT_PERM      = 4,
	EXIT_IOCTL     = 5,
};

#define KVM_DEVICE "/dev/kvm"

static const char *errname(int err)
{
	switch (err) {
	case ENOENT:  return "ENOENT (device node does not exist)";
	case EACCES:  return "EACCES (no permission)";
	case ENODEV:  return "ENODEV (KVM module not loaded / not supported)";
	case ENXIO:   return "ENXIO (no such device or address)";
	case EBUSY:   return "EBUSY (already in use)";
	case EINVAL:  return "EINVAL (bad ioctl argument)";
	case ENOTTY:  return "ENOTTY (not a KVM device / ioctl unsupported)";
	default:      return strerror(err);
	}
}

int main(void)
{
	int fd, version, expected, rc = EXIT_OK;

	printf("device        : %s\n", KVM_DEVICE);

	fd = open(KVM_DEVICE, O_RDWR | O_CLOEXEC);
	if (fd < 0) {
		int err = errno;

		printf("status        : cannot open\n");
		fprintf(stderr, "error         : %s\n", errname(err));

		if (err == ENOENT) {
			fprintf(stderr,
				"hint          : KVM node absent. Load the module and\n"
				"                check firmware virtualization is enabled:\n"
				"                  sudo modprobe kvm_intel   # or kvm_amd\n"
				"                  egrep -c '(vmx|svm)' /proc/cpuinfo\n"
				"                (a container also needs --device /dev/kvm)\n");
			return EXIT_NODEV;
		}
		if (err == EACCES) {
			fprintf(stderr,
				"hint          : add yourself to the 'kvm' group, then re-login:\n"
				"                  sudo usermod -aG kvm \"$USER\"\n");
			return EXIT_PERM;
		}
		return EXIT_IOCTL;
	}
	printf("status        : open ok (O_RDWR)\n");

	version = ioctl(fd, KVM_GET_API_VERSION, 0);
	if (version < 0) {
		fprintf(stderr, "error         : KVM_GET_API_VERSION failed: %s\n",
			errname(errno));
		close(fd);
		return EXIT_IOCTL;
	}

	expected = KVM_API_VERSION;
	printf("kernel API    : %d\n", version);
	printf("header API    : %d  (from <linux/kvm.h>)\n", expected);
	printf("ioctl number  : 0x%lx  (KVM_GET_API_VERSION)\n",
	       (unsigned long)KVM_GET_API_VERSION);

	if (version == expected) {
		printf("status        : MATCH\n");
		printf("result        : KVM usable, API %d\n", version);
	} else {
		printf("status        : MISMATCH\n");
		fprintf(stderr,
			"error         : kernel reports API %d, headers say %d.\n"
			"                Install matching headers: linux-headers-$(uname -r)\n",
			version, expected);
		rc = EXIT_MISMATCH;
	}

	close(fd);
	return rc;
}
