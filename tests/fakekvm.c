/*
 * tests/fakekvm.c - LD_PRELOAD shim that stands in for /dev/kvm.
 *
 * WHY THIS EXISTS
 *   The VMM can only be exercised end to end on a host with KVM. CI images and
 *   sandboxes usually have none, which would leave the run loop -- the part most
 *   likely to be wrong -- untested. This shim implements the ioctls we use plus
 *   a small x86 interpreter (real mode + 32-bit protected mode, the subset our
 *   guest payloads use). The real vmmon binary then executes the real guest
 *   bytes from the real registered memory and takes the real KVM_EXIT_IO /
 *   KVM_EXIT_HLT paths.
 *
 * WHAT IT IS NOT
 *   Not an emulator, not a KVM replacement, and not proof that anything works on
 *   real hardware. It runs only our small real-mode/protected-mode payloads and
 *   validates nothing about the CPU. `make test` labels these results
 *   "[FAKE KVM shim]" for exactly that reason.
 *
 * INTERPRETER SCOPE
 *   real mode:   mov r16,imm16  mov cr0,r32  lgdt [addr24]  ljmp ptr16:32
 *                lodsb  test al,al  jz/jmp rel8  out dx,al  hlt  cli
 *   32-bit mode: mov r32,imm32   mov r16,imm16  mov Sreg,r16  lodsb
 *                test al,al  jz/jmp rel8  out dx,al  hlt
 *
 * Build/run:
 *   gcc -shared -fPIC -D_GNU_SOURCE -o build/tests/fakekvm.so tests/fakekvm.c -ldl
 *   LD_PRELOAD=build/tests/fakekvm.so ./build/vmmon -g build/guest/pm.bin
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

#define MAX_RUN_PAGE  (sizeof(struct kvm_run) + 4096)

/* ------------------------------------------------------------------ hooks */

static int (*real_open)(const char *, int, ...);
static int (*real_close)(int);
static void *(*real_mmap)(void *, size_t, int, int, int, off_t);

static void *resolve(const char *name)
{
	return dlsym(RTLD_NEXT, name);
}

/* --------------------------------------------------------------- VM state */

static uint8_t *g_region;      /* host pointer from KVM_SET_USER_MEMORY_REGION */
static uint64_t g_region_size;
static uint64_t g_region_gpa;

static struct kvm_run *g_run;
static struct kvm_regs g_regs;
static struct kvm_sregs g_sregs;
static int g_have_regs;

static uint64_t g_gdt_base;
static uint16_t g_gdt_limit;
static int g_gdt_valid;

/*
 * Where the GDT actually lives on the host. The guest builds its table wherever
 * it likes, and KVM translates guest-physical to host addresses through the
 * registered memory region. We must do the same: assuming "it is where the
 * image is loaded" breaks the moment the image layout changes.
 */
static int g_gdt_host_known;
static uint64_t g_gdt_host_off;

/* Descriptor of the code segment the guest is currently executing. */
static struct kvm_segment g_cs_desc;

/* Guest CPU state, kept across KVM_RUN calls like a real vCPU. */
static struct {
	uint32_t gpr[8];  /* eax ecx edx ebx esp ebp esi edi */
	int32_t  eip;     /* 16-bit in real mode (masked), 32-bit once CS.D=1 */
	int zf;
	int pm;           /* CR0.PE */
	int db;           /* active code segment D bit */
} cpu;

enum { R_AX, R_CX, R_DX, R_BX, R_SP, R_BP, R_SI, R_DI };

/* ------------------------------------------------------------ guest memory */

static uint8_t mem_rd(uint16_t addr)
{
	uint64_t gpa;

	if (g_region == NULL)
		return 0;
	gpa = g_region_gpa + addr;
	if (gpa < g_region_gpa || gpa - g_region_gpa >= g_region_size)
		return 0;
	return g_region[gpa - g_region_gpa];
}

static uint16_t rd16(uint16_t a)
{
	return (uint16_t)(mem_rd(a) | (mem_rd((uint16_t)(a + 1)) << 8));
}

static uint32_t rd32(uint16_t a)
{
	return (uint32_t)rd16(a) | ((uint32_t)rd16((uint16_t)(a + 2)) << 16);
}

/* The instruction pointer is 16-bit in real mode (no CS.D) and 32-bit once the
 * guest has far-jumped into the flat D=1 code segment. Keeping one field avoids
 * the classic bug where the two copies silently diverge at the mode switch. */
static uint16_t at(void)
{
	return (uint16_t)((uint32_t)cpu.eip & 0xFFFF);
}

static uint8_t fetch8(void)
{
	return mem_rd(at());
}

static void advance(int n)
{
	if (cpu.db)
		cpu.eip += n;
	else
		cpu.eip = (cpu.eip + n) & 0xFFFF;
}

enum step_result {
	STEP_CONTINUE = 0,
	STEP_HLT      = 1,
	STEP_IO_OUT   = 2,
	STEP_SHUTDOWN = 3,
	STEP_INVALID  = -1,
};

/* ---------------------------------------------------- descriptor caches */

/*
 * Read a descriptor out of the GDT the guest loaded. Returns 0 if the table
 * does not lie in registered memory.
 */
static int read_descriptor(uint64_t host_off, unsigned index,
			   struct kvm_segment *out)
{
	uint8_t d[8];
	uint64_t addr = host_off + (uint64_t)index * 8;
	int i;

	if (g_region == NULL || addr + 8 > g_region_size)
		return -1;
	for (i = 0; i < 8; i++)
		d[i] = g_region[addr + (uint64_t)i];

	memset(out, 0, sizeof(*out));
	out->base = (uint32_t)d[2] | ((uint32_t)d[3] << 8) |
		    ((uint32_t)d[4] << 16) | ((uint32_t)d[7] << 24);
	out->limit = (uint32_t)d[0] | ((uint32_t)d[1] << 8) |
		     ((uint32_t)(d[6] & 0x0F) << 16);
	if (d[6] & 0x80) /* G: limit in 4 KiB pages */
		out->limit = (out->limit << 12) | 0xFFF;
	out->type = d[5] & 0x0F;
	out->s = (d[5] >> 4) & 1;
	out->dpl = (d[5] >> 5) & 3;
	out->present = (d[5] >> 7) & 1;
	out->avl = (d[6] >> 4) & 1;
	out->l = (d[6] >> 5) & 1;
	out->db = (d[6] >> 6) & 1;
	return 0;
}

static uint64_t gpa_to_host_off(uint64_t gpa)
{
	return gpa - g_region_gpa;
}

/*
 * Execute one instruction. `pm` is cpu.pm, so the same opcode means something
 * different before and after the guest flips CR0.PE -- which is exactly the
 * transition we want the shim to model.
 */
static enum step_result do_ljmp(int prefixed)
{
	uint16_t pc = at();
	uint16_t target, sel;
	struct kvm_segment d;

	if (cpu.db) {
		/* not modelled: far jumps inside 32-bit code */
		return STEP_INVALID;
	}

	if (prefixed) {
		/* 0x66 EA off32:sel16 -- enter a 32-bit code segment */
		target = rd16((uint16_t)(pc + 1));
		sel = rd16((uint16_t)(pc + 5));
	} else {
		/* EA off16:sel16 -- plain 16-bit far jump */
		target = rd16((uint16_t)(pc + 1));
		sel = rd16((uint16_t)(pc + 3));
	}

	/* The descriptor must be a present ring-0 32-bit code segment. D=1 and
	 * a code type are what matter; G (page granularity) is optional. */
	if (!g_gdt_valid || sel == 0 || sel + 7 > g_gdt_limit)
		return STEP_INVALID;
	if (!g_gdt_host_known)
		return STEP_INVALID;
	if (read_descriptor(g_gdt_host_off, sel >> 3, &d) < 0)
		return STEP_INVALID;
	if (!d.present || !d.s || d.l || !d.db || !(d.type & 0x08))
		return STEP_INVALID;

	g_cs_desc = d;
	g_sregs.cs.base = d.base;
	g_sregs.cs.limit = d.limit;
	g_sregs.cs.db = d.db;
	g_sregs.cs.g = d.g;
	g_sregs.cs.type = d.type;
	g_sregs.cs.present = 1;
	g_sregs.cs.selector = sel;

	cpu.eip = target;
	cpu.db = 1;
	return STEP_CONTINUE;
}

static enum step_result step(void)
{
	uint8_t op = fetch8();


	if (!cpu.pm) {
		/* ---------------- real mode ---------------- */
		if (op >= 0xB8 && op <= 0xBF) {
			cpu.gpr[op - 0xB8] = rd16((uint16_t)(at() + 1));
			advance(3);
			return STEP_CONTINUE;
		}
		switch (op) {
		case 0xCD: /* int imm8: not emulated */
			return STEP_SHUTDOWN;
		case 0xFA: /* cli */
			advance(1);
			return STEP_CONTINUE;
		case 0xFB: /* sti */
			advance(1);
			return STEP_CONTINUE;
		case 0x90: /* nop */
			advance(1);
			return STEP_CONTINUE;
		default:
			break;
		}
	}

	/* 0xEA must be handled before the generic 0x66 prefix logic: the prefixed
	 * far jump shares the opcode but has a different operand layout. */
	if (op == 0xEA)
		return do_ljmp(0);

	switch (op) {
	case 0xFA: /* cli */
		advance(1);
		return STEP_CONTINUE;
	case 0x90: /* nop */
		advance(1);
		return STEP_CONTINUE;

	case 0x0F: { /* two-byte opcodes */
		uint8_t op2 = mem_rd((uint16_t)(at() + 1));

		if (op2 == 0x01) { /* lgdt m16&32 (48-bit) */
			uint8_t modrm = mem_rd((uint16_t)(at() + 2));

			if (modrm == 0x16) { /* lgdt [disp16] */
				uint16_t off = (uint16_t)at();
				uint16_t operand = rd16((uint16_t)(off + 3));

				g_gdt_limit = rd16(operand);
				g_gdt_base = rd32((uint16_t)(operand + 2));
				g_gdt_valid = 1;
				/* base is a guest-physical address (base-0 flat
				 * segments in real mode) */
				if (g_region != NULL &&
				    g_gdt_base >= g_region_gpa &&
				    g_gdt_base - g_region_gpa + g_gdt_limit + 1
					    <= g_region_size) {
					g_gdt_host_off =
						gpa_to_host_off(g_gdt_base);
					g_gdt_host_known = 1;
				} else {
					g_gdt_host_known = 0;
				}
				advance(5);
				return STEP_CONTINUE;
			}
			return STEP_INVALID;
		}
		if (op2 == 0x20 && mem_rd((uint16_t)(at() + 2)) == 0xC0) {
			/* mov r32, cr0 */
			cpu.gpr[R_AX] = cpu.pm ? 1u : 0u;
			advance(3);
			return STEP_CONTINUE;
		}
		if (op2 == 0x22 && mem_rd((uint16_t)(at() + 2)) == 0xC0) {
			/* mov cr0, r32 */
			cpu.pm = (cpu.gpr[R_AX] & 1) != 0;
			advance(3);
			return STEP_CONTINUE;
		}
		return STEP_INVALID;
	}

	case 0x66: /* operand-size prefix: legal in both modes */
		{
			/* Every table below is defined on the *unprefixed* opcode,
			 * so decode at()+1 and then advance past the prefix too. */
			uint16_t pc = at();
			uint8_t op2 = mem_rd((uint16_t)(pc + 1));

			if (op2 == 0xEA) /* 66 EA: enter 32-bit code */
				return do_ljmp(1);

			/* or eax, imm8 -- the "set CR0.PE" idiom; used in real mode
			 * as well, so it comes before the mode check. */
			if (op2 == 0x83 && mem_rd((uint16_t)(pc + 2)) == 0xC8) {
				cpu.gpr[R_AX] |= mem_rd((uint16_t)(pc + 3));
				advance(4);
				return STEP_CONTINUE;
			}

			if (!cpu.pm)
				return STEP_INVALID;

			/* 66 B8+r: mov r16, imm16 (the prefix *shrinks* the
			 * operand to 16 bits). Encoding length is 4, not 6 --
			 * getting this wrong silently skips instructions. */
			if (op2 >= 0xB8 && op2 <= 0xBF) {
				cpu.gpr[op2 - 0xB8] =
					(cpu.gpr[op2 - 0xB8] & 0xFFFF0000u) |
					rd16((uint16_t)(pc + 2));
				advance(4);
				return STEP_CONTINUE;
			}
			return STEP_INVALID;
		}

	case 0x8E: /* mov Sreg, r/m16 (register form) */
		if (!cpu.pm)
			return STEP_INVALID;
		{
			enum { ES = 0, CS = 1, SS = 2, DS = 3, FS = 4, GS = 5 };
			uint8_t modrm = mem_rd((uint16_t)(cpu.eip + 1));
			int seg = (modrm >> 3) & 7;
			int reg = modrm & 7;
			const struct kvm_segment *want = NULL;

			switch (seg) {
			case ES: want = &g_sregs.es; break;
			case SS: want = &g_sregs.ss; break;
			case DS: want = &g_sregs.ds; break;
			case FS: want = &g_sregs.fs; break;
			case GS: want = &g_sregs.gs; break;
			default: return STEP_INVALID; /* loading CS needs far jmp */
			}
			{
				uint16_t sel = (uint16_t)cpu.gpr[reg];
				struct kvm_segment sd;

				/* The selector must point at a readable GDT
				 * entry... */
				if (!g_gdt_valid || !g_gdt_host_known ||
				    sel == 0 || sel + 7 > g_gdt_limit)
					return STEP_INVALID;
				if (read_descriptor(g_gdt_host_off, sel >> 3,
						    &sd) < 0)
					return STEP_INVALID;
				/* ...and it must be a 32-bit data descriptor,
				 * not some random byte in the table. */
				if (!sd.present || !sd.s || sd.l || !sd.db ||
				    (sd.type & 0x08))
					return STEP_INVALID;
			}
			(void)want;
			advance(2);
			return STEP_CONTINUE;
		}

	case 0xBC:
		/* 32-bit: mov esp, imm32 ; 16-bit: mov sp, imm16 */
		if (!cpu.pm)
			return STEP_INVALID;
		if (cpu.db) {
			cpu.gpr[R_SP] = rd32((uint16_t)(cpu.eip + 1));
			advance(5);
		} else {
			cpu.gpr[R_SP] = rd16((uint16_t)(cpu.eip + 1));
			advance(3);
		}
		return STEP_CONTINUE;

	case 0xBE: /* mov esi, imm32 / mov si, imm16 */
		if (!cpu.pm)
			return STEP_INVALID;
		if (cpu.db) {
			cpu.gpr[R_SI] = rd32((uint16_t)(cpu.eip + 1));
			advance(5);
		} else {
			cpu.gpr[R_SI] = rd16((uint16_t)(cpu.eip + 1));
			advance(3);
		}
		return STEP_CONTINUE;

	case 0xBA: /* mov dx, imm16 */
		if (!cpu.pm)
			return STEP_INVALID;
		cpu.gpr[R_DX] = rd16((uint16_t)(cpu.eip + 1));
		advance(3);
		return STEP_CONTINUE;

	case 0xAC: /* lodsb */
		cpu.gpr[R_AX] = (cpu.gpr[R_AX] & 0xFF00) | mem_rd((uint16_t)cpu.gpr[R_SI]);
		cpu.gpr[R_SI]++;
		advance(1);
		return STEP_CONTINUE;

	case 0x84: { /* test al, al */
		uint8_t modrm = mem_rd((uint16_t)(at() + 1));

		if (modrm != 0xC0)
			return STEP_INVALID;
		cpu.zf = ((cpu.gpr[R_AX] & 0xFF) == 0);
		advance(2);
		return STEP_CONTINUE;
	}

	case 0x74: { /* jz rel8 */
		int8_t rel = (int8_t)mem_rd((uint16_t)(at() + 1));
		uint32_t next = (uint32_t)at() + 2;

		if (cpu.zf) {
			if (cpu.db)
				cpu.eip = (int32_t)(next + rel);
			else
				cpu.eip = (int32_t)((next + rel) & 0xFFFF);
		} else {
			advance(2);
		}
		return STEP_CONTINUE;
	}

	case 0xEB: { /* jmp rel8 */
		int8_t rel = (int8_t)mem_rd((uint16_t)(at() + 1));

		if (cpu.db)
			cpu.eip += 2 + rel;
		else
			cpu.eip = (cpu.eip + 2 + rel) & 0xFFFF;
		return STEP_CONTINUE;
	}

	case 0xEE: /* out dx, al */
		advance(1);
		return STEP_IO_OUT;

	case 0xF4: /* hlt */
		advance(1);
		return STEP_HLT;

	default:
		return STEP_INVALID;
	}
}

static void raise_io_exit(uint8_t value)
{
	size_t off = offsetof(struct kvm_run, io) + sizeof(g_run->io);

	g_run->exit_reason = KVM_EXIT_IO;
	g_run->io.direction = KVM_EXIT_IO_OUT;
	g_run->io.size = 1;
	g_run->io.port = (uint16_t)cpu.gpr[R_DX];
	g_run->io.count = 1;
	g_run->io.data_offset = (__u8)off;
	((uint8_t *)g_run + off)[0] = value;
}

static int fake_run(void)
{
	if (!g_have_regs) {
		errno = EINVAL;
		return -1;
	}

	for (;;) {
		enum step_result r = step();

		if (r == STEP_CONTINUE)
			continue;

		if (r == STEP_IO_OUT) {
			raise_io_exit((uint8_t)cpu.gpr[R_AX]);
			return 0;
		}
		if (r == STEP_HLT) {
			g_run->exit_reason = KVM_EXIT_HLT;
			return 0;
		}
		if (r == STEP_SHUTDOWN) {
			g_run->exit_reason = KVM_EXIT_SHUTDOWN;
			return 0;
		}

		/* Unsupported opcode: report it loudly, then shut down the way a
		 * triple fault would. */
		fprintf(stderr,
			"fakekvm: unsupported opcode 0x%02x at %04x:%04x (pm=%d)\n",
			mem_rd((uint16_t)at()),
			g_sregs.cs.selector,
			(uint16_t)at(), cpu.pm);
		g_run->exit_reason = KVM_EXIT_SHUTDOWN;
		return 0;
	}
}

/* ------------------------------------------------------------ file hooks */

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

/* The VMM is built with -D_FILE_OFFSET_BITS=64, so its open() resolves to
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
		/* Anonymous and shared: there is no real vCPU fd, and both the
		 * VMM (I/O data byte) and this shim (exit_reason) write here. */
		g_run = real_mmap(NULL, MAX_RUN_PAGE, PROT_READ | PROT_WRITE,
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

/* ---------------------------------------------------------------- ioctl */

static int fake_ioctl(int fd, unsigned long req, void *arg)
{
	if (fd == FAKE_SYS_FD) {
		switch (req) {
		case KVM_GET_API_VERSION:
			return KVM_API_VERSION;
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
			return (int)MAX_RUN_PAGE;
		case KVM_GET_REGS:
			memcpy(arg, &g_regs, sizeof(g_regs));
			return 0;
		case KVM_SET_REGS:
			memcpy(&g_regs, arg, sizeof(g_regs));
			g_have_regs = 1;
			/* Installing registers is a reset, and entry state comes
			 * from the VMM, so this genuinely tests its setup. */
			cpu.eip = (int32_t)g_regs.rip;
			cpu.db = 0;
			cpu.pm = 0;
			cpu.zf = 1;
			memset(cpu.gpr, 0, sizeof(cpu.gpr));
			return 0;
		case KVM_GET_SREGS:
			memcpy(arg, &g_sregs, sizeof(g_sregs));
			return 0;
		case KVM_SET_SREGS:
			memcpy(&g_sregs, arg, sizeof(g_sregs));
			cpu.pm = (g_sregs.cr0 & 1) != 0;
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
		return fake_ioctl(fd, req, arg);

	if (real_ioctl == NULL)
		real_ioctl = resolve("ioctl");
	return real_ioctl(fd, req, arg);
}
