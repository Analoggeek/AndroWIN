/*
 * tests/fakekvm.c - LD_PRELOAD shim that stands in for /dev/kvm.
 *
 * WHY THIS EXISTS
 *   The VMM can only be exercised end to end on a host with KVM. CI images and
 *   sandboxes usually have none, which would leave the run loop -- the part most
 *   likely to be wrong -- untested. This shim implements the ioctls we use plus
 *   a tiny interpreter for the exact 8086 instruction subset our milestone-1
 *   payload uses. The real vmmon binary then executes the real guest bytes from
 *   the real registered memory and takes the real KVM_EXIT_IO / KVM_EXIT_HLT
 *   code paths.
 *
 * WHAT IT IS NOT
 *   Not an emulator, not a KVM replacement, and not proof that anything works on
 *   real hardware. It runs only tiny real-mode payloads and validates nothing
 *   about the CPU. `make test` labels these results "fake" for that reason.
 *
 * Build/run:
 *   gcc -shared -fPIC -D_GNU_SOURCE -o build/tests/fakekvm.so tests/fakekvm.c -ldl
 *   LD_PRELOAD=build/tests/fakekvm.so ./build/vmmon -g build/guest/hello.bin
 */
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/types.h>

#include <linux/kvm.h>

#define FAKE_SYS_FD  1000
#define FAKE_VM_FD   1001
#define FAKE_VCPU_FD 1002

#ifndef KVM_GET_VCPU_MMAP_SIZE
#define KVM_GET_VCPU_MMAP_SIZE _IO(KVMIO, 0x04)
#endif

static int (*real_open)(const char *, int, ...);
static int (*real_close)(int);
static void *(*real_mmap)(void *, size_t, int, int, int, off_t);

static uint8_t *g_region;      /* host pointer from KVM_SET_USER_MEMORY_REGION */
static uint64_t g_region_size;
static uint64_t g_region_gpa;

static struct kvm_run *g_run;  /* page handed out for KVM_GET_VCPU_MMAP_SIZE */
static struct kvm_regs g_regs;
static struct kvm_sregs g_sregs;

static int g_have_regs;

static void *resolve(const char *name)
{
	return dlsym(RTLD_NEXT, name);
}

static int fake_open(const char *path, int flags, mode_t mode)
{
	if (real_open == NULL)
		real_open = resolve("open");

	if (strcmp(path, "/dev/kvm") == 0) {
		static int announced;

		if (!announced) {
			fprintf(stderr,
				"fakekvm: WARNING: simulating /dev/kvm - this "
				"is NOT KVM\n");
			announced = 1;
		}
		return FAKE_SYS_FD;
	}
	return real_open(path, flags, mode);
}

static mode_t va_mode(int flags, va_list ap)
{
	if (flags & O_CREAT)
		return (mode_t)va_arg(ap, int);
	return 0;
}

int open(const char *path, int flags, ...)
{
	va_list ap;
	mode_t mode;

	va_start(ap, flags);
	mode = va_mode(flags, ap);
	va_end(ap);
	return fake_open(path, flags, mode);
}

/* The VMM is built with -D_FILE_OFFSET_BITS=64, so its open() call resolves to
 * open64. Both symbols must be interposed or the shim is silently bypassed. */
int open64(const char *path, int flags, ...)
{
	va_list ap;
	mode_t mode;

	va_start(ap, flags);
	mode = va_mode(flags, ap);
	va_end(ap);
	return fake_open(path, flags, mode);
}

int close(int fd)
{
	if (real_close == NULL)
		real_close = resolve("close");
	if (fd == FAKE_SYS_FD || fd == FAKE_VM_FD || fd == FAKE_VCPU_FD)
		return 0;
	return real_close(fd);
}

static void *fake_mmap(void *addr, size_t len, int prot, int flags,
		       int fd, off_t off)
{
	if (real_mmap == NULL)
		real_mmap = resolve("mmap");

	if (fd == FAKE_VCPU_FD) {
		(void)len;
		/* Anonymous and shared: there is no real vCPU fd, and the VMM
		 * writes the I/O data byte into this page while we write
		 * exit_reason into it. Same bytes, MAP_SHARED. */
		g_run = real_mmap(NULL, sizeof(struct kvm_run) + 4096,
				  PROT_READ | PROT_WRITE,
				  MAP_SHARED | MAP_ANONYMOUS, -1, 0);
		if (g_run == MAP_FAILED) {
			g_run = NULL;
			errno = ENOMEM;
		}
		return g_run;
	}
	return real_mmap(addr, len, prot, flags, fd, off);
}

void *mmap(void *addr, size_t len, int prot, int flags, int fd, off_t off)
{
	return fake_mmap(addr, len, prot, flags, fd, off);
}

/* Same -D_FILE_OFFSET_BITS=64 story as open64: the caller uses mmap64. */
void *mmap64(void *addr, size_t len, int prot, int flags, int fd, off_t off)
{
	return fake_mmap(addr, len, prot, flags, fd, off);
}

/* ------------------------------------------------------------------ guest RAM */

static uint8_t mem_rd(uint16_t addr)
{
	uint64_t gpa = g_region_gpa + addr;

	if (g_region == NULL || gpa < g_region_gpa ||
	    gpa - g_region_gpa >= g_region_size)
		return 0;
	return g_region[gpa - g_region_gpa];
}

static uint16_t mem_rd16(uint16_t addr)
{
	return (uint16_t)(mem_rd(addr) | (mem_rd((uint16_t)(addr + 1)) << 8));
}

/* ------------------------------------------------------ tiny 8086 interpreter */

enum step_result {
	STEP_CONTINUE = 0,
	STEP_HLT      = 1,
	STEP_IO_OUT   = 2,
	STEP_INVALID  = -1,
};

static uint16_t ip;
static uint16_t dx;
static uint16_t si;
static uint8_t al;
static int zf;

static enum step_result step(void)
{
	uint8_t op = mem_rd(ip);

	switch (op) {
	case 0xBA: /* mov dx, imm16 */
		dx = mem_rd16((uint16_t)(ip + 1));
		ip += 3;
		return STEP_CONTINUE;
	case 0xBE: /* mov si, imm16 */
		si = mem_rd16((uint16_t)(ip + 1));
		ip += 3;
		return STEP_CONTINUE;
	case 0xAC: /* lodsb */
		al = mem_rd(si);
		si++;
		ip += 1;
		return STEP_CONTINUE;
	case 0x84: /* test al, al (modrm C0) */
		if (mem_rd((uint16_t)(ip + 1)) != 0xC0)
			return STEP_INVALID;
		zf = (al == 0);
		ip += 2;
		return STEP_CONTINUE;
	case 0x74: /* jz rel8 */
		ip = zf ? (uint16_t)(ip + 2 + (int8_t)mem_rd((uint16_t)(ip + 1)))
			: (uint16_t)(ip + 2);
		return STEP_CONTINUE;
	case 0xEB: /* jmp rel8 */
		ip = (uint16_t)(ip + 2 + (int8_t)mem_rd((uint16_t)(ip + 1)));
		return STEP_CONTINUE;
	case 0xEE: /* out dx, al */
		ip += 1;
		return STEP_IO_OUT;
	case 0xF4: /* hlt */
		ip += 1;
		return STEP_HLT;
	default:
		return STEP_INVALID;
	}
}

static void raise_io_exit(uint8_t value)
{
	/* data_offset is relative to the start of kvm_run; place the byte in
	 * the union's io.data[] area, exactly where KVM puts it. */
	size_t off = offsetof(struct kvm_run, io) + sizeof(g_run->io);

	g_run->exit_reason = KVM_EXIT_IO;
	g_run->io.direction = KVM_EXIT_IO_OUT;
	g_run->io.size = 1;
	g_run->io.port = dx;
	g_run->io.count = 1;
	g_run->io.data_offset = (__u8)off;
	((uint8_t *)g_run + off)[0] = value;
}

/* ---------------------------------------------------------------- ioctl side */

static int fake_get_api_version(void)
{
	return KVM_API_VERSION;
}

static int fake_run(void)
{
	/* CPU state lives across KVM_RUN calls: the guest is paused at an OUT
	 * and resumed by the next KVM_RUN. State is only reset when the VMM
	 * installs new registers via KVM_SET_REGS (see below), which is exactly
	 * how a real vCPU behaves. */
	if (!g_have_regs) {
		errno = EINVAL;
		return -1;
	}

	for (;;) {
		enum step_result r = step();

		if (r == STEP_CONTINUE)
			continue;

		g_regs.rip = ip;

		if (r == STEP_IO_OUT) {
			raise_io_exit(al);
			return 0;
		}
		if (r == STEP_HLT) {
			g_run->exit_reason = KVM_EXIT_HLT;
			return 0;
		}

		/* Unsupported opcode: surface it the way KVM would, as a
		 * triple-fault-ish shutdown, so the VMM's fatal path is used. */
		g_run->exit_reason = KVM_EXIT_SHUTDOWN;
		return 0;
	}
}

#ifndef _IOCTL_IOCTL_H /* glibc already declares ioctl; we only implement it */
#endif

static int g_api_checked;

int fakekvm_ioctl(int fd, unsigned long req, void *arg)
{
	(void)g_api_checked;

	if (fd == FAKE_SYS_FD) {
		switch (req) {
		case KVM_GET_API_VERSION:
			return fake_get_api_version();
		case KVM_CREATE_VM:
			return FAKE_VM_FD;
		default:
			errno = ENOTTY;
			return -1;
		}
	}

	if (fd == FAKE_VM_FD) {
		switch (req) {
		case KVM_CREATE_VCPU:
			return FAKE_VCPU_FD;
		case KVM_SET_USER_MEMORY_REGION: {
			struct kvm_userspace_memory_region *m = arg;

			g_region = (uint8_t *)(uintptr_t)m->userspace_addr;
			g_region_size = m->memory_size;
			g_region_gpa = m->guest_phys_addr;
			return 0;
		}
		default:
			errno = ENOTTY;
			return -1;
		}
	}

	if (fd == FAKE_VCPU_FD) {
		switch (req) {
		case KVM_GET_VCPU_MMAP_SIZE:
			return (int)(sizeof(struct kvm_run) + 4096);
		case KVM_GET_REGS:
			memcpy(arg, &g_regs, sizeof(g_regs));
			return 0;
		case KVM_SET_REGS:
			memcpy(&g_regs, arg, sizeof(g_regs));
			g_have_regs = 1;
			/* Installing registers is a reset: entry RIP comes from
			 * the VMM's real-mode setup, so this genuinely tests it. */
			ip = (uint16_t)g_regs.rip;
			dx = 0;
			si = 0;
			al = 0;
			zf = 1;
			return 0;
		case KVM_GET_SREGS:
			memcpy(arg, &g_sregs, sizeof(g_sregs));
			return 0;
		case KVM_SET_SREGS:
			memcpy(&g_sregs, arg, sizeof(g_sregs));
			return 0;
		case KVM_RUN:
			return fake_run();
		default:
			errno = ENOTTY;
			return -1;
		}
	}

	errno = EBADF;
	return -1;
}

/*
 * Interpose ioctl(). glibc exposes it as a variadic symbol, so match that and
 * forward anything that is not ours to the real libc.
 */
int ioctl(int fd, unsigned long req, ...)
{
	static int (*real_ioctl)(int, unsigned long, void *);
	va_list ap;
	void *arg;

	va_start(ap, req);
	arg = va_arg(ap, void *);
	va_end(ap);

	if (fd == FAKE_SYS_FD || fd == FAKE_VM_FD || fd == FAKE_VCPU_FD)
		return fakekvm_ioctl(fd, req, arg);

	if (real_ioctl == NULL)
		real_ioctl = resolve("ioctl");
	return real_ioctl(fd, req, arg);
}
