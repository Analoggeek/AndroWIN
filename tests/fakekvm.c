/*
 * tests/fakekvm.c - LD_PRELOAD shim that stands in for /dev/kvm.
 *
 * WHY THIS EXISTS
 *   The VMM can only be exercised end to end on a host with KVM. CI images and
 *   sandboxes usually have none, which would leave the run loop -- the part most
 *   likely to be wrong -- untested. This shim implements the ioctls we use plus
 *   a small x86 interpreter (real mode + 32-bit protected mode, the subset our
 *   payloads use). The real vmmon binary then executes the real guest bytes from
 *   the real registered memory and takes the real KVM_EXIT_IO / HLT / fault
 *   paths.
 *
 * WHAT IT IS NOT
 *   Not an emulator, not a KVM replacement, and not proof that anything works on
 *   real hardware. It never pushes an exception frame, so a guest handler that
 *   returns with IRET cannot work here. `make test` labels these results
 *   "[FAKE KVM shim]" for exactly that reason.
 *
 * INTERPRETER SCOPE
 *   real mode:   mov r16,imm16   mov cr0,r32   lgdt [abs]   ljmp ptr16:32
 *                or eax,imm8     lodsb  test al,al  jz/jmp rel8  out  hlt  cli
 *   32-bit:      mov r16,r32     mov Sreg,r16  mov dx,imm16  mov esi/esp,imm32
 *                lgdt/lidt [abs] call rel32  ret  push/pop r32
 *                movzx r32,r/m8|r/m16   cmp/and/or/add/sub/xor r32,imm8
 *                cmp al,imm8   cmp eax,imm32   rol/ror/shl r32,imm8
 *                inc/dec r32   loop rel8   jcc rel8 (jz/jnz/jb/jae/ja/jbe)
 *                lodsb/stosb  test al,al  out  hlt
 *
 *   Memory operands are decoded from the real instruction stream, SIB byte
 *   included: the payload's own stack reads (`movzwl 2(%esp)`) are SIB-encoded,
 *   and a decoder that rejects SIB cannot debug anything that uses the stack.
 *
 * Build/run:
 *   gcc -shared -fPIC -D_GNU_SOURCE -o build/tests/fakekvm.so tests/fakekvm.c -ldl
 *   LD_PRELOAD=build/tests/fakekvm.so ./build/vmmon -g build/guest/idt.bin
 */
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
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

#define MAX_RUN_PAGE (sizeof(struct kvm_run) + 4096)

enum { R_AX, R_CX, R_DX, R_BX, R_SP, R_BP, R_SI, R_DI };

/* ===================================================================== state */

static int (*real_open)(const char *, int, ...);
static int (*real_close)(int);
static void *(*real_mmap)(void *, size_t, int, int, int, off_t);

/*
 * Memory regions, not one region.
 *
 * A firmware boot needs at least two: low RAM, and read-only CODE anchored to
 * the top of the 4 GiB space with a variable store below it. KVM keys every
 * access by guest-physical address across all registered slots, so the shim has
 * to as well -- one region cannot model the multi-gigabyte gap, and pretending
 * it can would make "the CPU fetched its first instruction from ROM"
 * untestable, which is precisely what milestone 12 is about.
 *
 * g_region/g_region_size/g_region_gpa stay as the primary region (lowest guest
 * address): the interpreter's flat model assumes it, and keeping that
 * assumption in one place is what stops every opcode handler from needing to
 * know about firmware.
 */
#define FAKE_MAX_REGIONS 4

struct fake_region {
	uint8_t *host;
	uint64_t size;
	uint64_t gpa;
	uint32_t flags;
	int used;
};

static struct fake_region g_regions[FAKE_MAX_REGIONS];
static int g_nregions;

static uint8_t *g_region;      /* primary region, lowest guest address */
static uint64_t g_region_size;
static uint64_t g_region_gpa;

static struct fake_region *region_for(uint64_t gpa, uint64_t len)
{
	int i;

	for (i = 0; i < g_nregions; i++) {
		struct fake_region *r = &g_regions[i];

		if (!r->used)
			continue;
		/*
		 * Written as two subtractions rather than one addition on
		 * purpose. `gpa + len` overflows when an access straddles the
		 * top of the address space -- and firmware does exactly that:
		 * a 4-byte read at 0xFFFFFFFD has its last byte at 0x100000000,
		 * so the sum wraps to 0 and the access appears to be outside
		 * every region. The bytes then read as zero, which decodes as a
		 * jump to nothing. The whole reason the shim's addresses are
		 * 64-bit is to be able to say this; leaving the comparison in
		 * 32-bit-shaped arithmetic undoes it.
		 */
		if (gpa >= r->gpa && gpa - r->gpa <= r->size &&
		    len <= r->size - (gpa - r->gpa))
			return r;
	}
	return NULL;
}

static struct kvm_run *g_run;
static struct kvm_regs g_regs;
/* Physical address width the VMM installed via KVM_SET_CPUID2. */
static unsigned g_cpuid_phys_bits;
static struct kvm_sregs g_sregs;
static int g_have_regs;

/* Guest tables, as installed by the guest's LGDT / LIDT. */
static uint64_t g_gdt_base;
static uint16_t g_gdt_limit;
static int g_gdt_valid;

static uint64_t g_idt_base;
static uint16_t g_idt_limit;
static int g_idt_valid;

/* ISO style: 64-bit gates are 16 bytes with the offset split across three
 * fields, so gate size and field extraction both depend on the mode. */
#define IDT_GATE_LEGACY 8
#define IDT_GATE_LONG   16

/* Pending fault raised by the instruction most recently executed. */
static int g_fault_vec = -1;
static uint64_t g_fault_error;

/* Guest CPU state, kept across KVM_RUN calls like a real vCPU. */
static struct {
	/* One register file. Our long-mode payloads deliberately use 32-bit
	 * registers only (every address is < 4 GiB), so 32-bit storage is exact --
	 * and it keeps the interpreter honest about what it does and does not
	 * model. */
	uint32_t gpr[8];
	/*
	 * The 64-bit register file, used only by the long-mode decoder.
	 *
	 * Deliberately a *separate* array rather than a widening of gpr[] above.
	 * gpr[] is what the 32-bit interpreter has computed with since milestone
	 * 0, and 174 assertions depend on its exact truncation behaviour; a
	 * uint64_t gpr[8] would silently change the meaning of every
	 * `(uint32_t)cpu.gpr[...]` and `set_r8`/`gpr_set16` in that path.
	 *
	 * Sixteen entries, not eight: REX.R/X/B extend the register number to
	 * four bits, and OVMF's compiler emits %r8-%r15 constantly. Keeping them
	 * out of gpr[] means the 32-bit path cannot address a register it does
	 * not model.
	 *
	 * The two files are synchronised only on the paths that cross between
	 * modes (a far return, an interrupt frame), which is why those are the
	 * only places either one writes to the other.
	 */
	uint64_t gpr64[16];
	/*
	 * 64-bit, because firmware executes above 4 GiB. OVMF's PEI phase
	 * relocates itself to 0x100000000 and runs there, which is legal on
	 * x86-64 and is exactly where a 32-bit EIP stops being able to follow.
	 * (16 bits truncated a boot sector; 32 bits truncates a firmware.)
	 */
	uint64_t eip;
	/*
	 * IF -- the interrupt-enable flag.
	 *
	 * Needed only so the shim knows whether the guest is willing to take a
	 * timer interrupt. `cli`/`sti` are decoded in both modes and there is
	 * no EFLAGS image, so this is the one bit of it that anything here
	 * reads.
	 */
	int iflag;
	int zf;
	int cf;
	/*
	 * SF and OF, for the signed conditional branches.
	 *
	 * OVMF's firmware code compares signed loop counters and breaks on
	 * `jl`, so a shim with only CF/ZF either branches the wrong way or
	 * (worse) always takes the not-taken path and walks off the end of a
	 * table. They are computed by the same helpers that set CF/ZF, so
	 * there is no way for the two families to disagree.
	 */
	int sf;
	int of;
	int pm;         /* CR0.PE */
	int db;         /* active code segment D bit */
	int lm;         /* CS.L: 64-bit mode */
} cpu;

/* Paging on. Our guests identity-map the low 2 MiB, so we keep executing. */
static int g_paging;

/* ================================================================== memory */

static int g_region_warned;

/* An access in no registered region means the guest is executing or writing
 * unmapped memory. A real VMM sees a KVM_EXIT_MMIO; silently returning 0 hides
 * the bug, so say it once. */
static void warn_out_of_region(const char *what, uint64_t gpa)
{
	if (g_region_warned)
		return;
	g_region_warned = 1;
	fprintf(stderr,
		"fakekvm: %s at GPA 0x%llx is in no registered region\n",
		what, (unsigned long long)gpa);
}

/* A write into a read-only region is dropped, exactly as KVM drops it -- which
 * is why a VMM that maps CODE.fd writable looks fine until the variable store
 * is corrupt. The shim says so loudly instead. */
static int g_rom_warned;

static void warn_rom_write(uint64_t gpa)
{
	if (g_rom_warned)
		return;
	g_rom_warned = 1;
	fprintf(stderr, "fakekvm: write to read-only region at GPA 0x%llx "
		"(ignored)\n", (unsigned long long)gpa);
}

static uint8_t host_byte(uint64_t gpa)
{
	struct fake_region *r = region_for(gpa, 1);

	if (r == NULL) {
		warn_out_of_region("read", gpa);
		return 0;
	}
	return r->host[gpa - r->gpa];
}

/*
 * Reads at the top of the address space are the reason this family takes 64-bit
 * addresses all the way down. `host_rd16(gpa + 2)` with a uint32_t `gpa` wraps
 * 0xFFFFFFFF to 0x00000001, so a jmp whose displacement straddles 4 GiB read its
 * four bytes from 4 GiB below -- a plausible-looking displacement from the wrong
 * place, which is the worst kind of bug to have in an address translator.
 */
static uint16_t host_rd16(uint64_t gpa)
{
	return (uint16_t)(host_byte(gpa) | (host_byte(gpa + 1) << 8));
}

static uint32_t host_rd32(uint64_t gpa)
{
	return (uint32_t)host_rd16(gpa) |
	       ((uint32_t)host_rd16(gpa + 2) << 16);
}

static void host_wr8(uint64_t gpa, uint8_t v)
{
	struct fake_region *r = region_for(gpa, 1);

	if (r == NULL) {
		warn_out_of_region("write", gpa);
		return;
	}
	if (r->flags & KVM_MEM_READONLY) {
		warn_rom_write(gpa);
		return;
	}
	r->host[gpa - r->gpa] = v;
}

static void host_wr16(uint64_t gpa, uint16_t v)
{
	host_wr8(gpa, (uint8_t)v);
	host_wr8(gpa + 1, (uint8_t)(v >> 8));
}

static void host_wr32(uint64_t gpa, uint32_t v)
{
	int i;

	for (i = 0; i < 4; i++)
		host_wr8(gpa + (uint64_t)i, (uint8_t)(v >> (8 * i)));
}

/* Guest-physical fetch, through the flat segment model our guests use. */
/*
 * A guest-physical byte, addressed flat.
 *
 * The *penultimate* version added g_region_gpa, because the interpreter's EIP is
 * region-relative and every handler used mem_rd()/rd16() for operand fetches
 * too. That made data reads wrong: a flat 4 GiB segment addresses absolute
 * guest-physical memory, and adding the primary region's base to an absolute
 * address only works while that base is zero. It is not zero here: DS.base is 0
 * and CS spans the ROM, so `lodsb` from 0xFFFFFFF0 must land in the firmware
 * region, not 4 KiB into RAM.
 *
 * Instruction fetch does not come through here -- fetch8() uses lin_at().
 */
static uint8_t mem_rd(uint64_t addr)
{
	return host_byte(addr);
}

/*
 * Linear address of the instruction being executed.
 *
 * cpu.eip is an offset *within the primary region*: the interpreter increments
 * and branches within it and every handler reads its operands through
 * `at() + n`. For every payload before milestone 12 that is also the guest
 * address, because the primary region starts at 0.
 *
 * Reset-state firmware breaks that: CS.base is 0xFFFF0000, so CS:IP = F000:FFF0
 * is linear 0xFFFFFFF0, which lives in the ROM region. Fetch therefore rebases
 * onto whatever region contains CS.base + EIP. Keeping EIP itself
 * region-relative is deliberate -- making every operand read use a rebased
 * address made the interpreter write over the instruction it had just decoded,
 * because EIP had already advanced past it.
 */
/*
 * EIP is a *linear* address: branches set it from descriptor bases + offsets,
 * and advance() adds instruction lengths to it. CS.base is therefore already
 * folded in, and adding it again here would fetch from the wrong place the
 * moment CS stops being flat -- which is exactly what a reset does.
 *
 * (An earlier version kept EIP region-relative and rebased here. That worked
 * for one instruction, then the whole interpreter disagreed with itself about
 * what an address meant: branches computed linear targets while operands were
 * read region-relative, and every incorrect decode was a different bug.)
 */
static uint64_t lin_at(void)
{
	/*
	 * EIP is an *offset* inside CS, exactly as KVM models it: KVM_SET_REGS
	 * takes RIP as an offset and the segment base is folded in by the CPU.
	 * A reset is the case that makes this visible -- RIP is 0xFFF0 and
	 * CS.base is 0xFFFF0000, so the first fetch is 0xFFFFFFF0 -- but the
	 * rule holds everywhere, and a flat payload has base 0, so nothing else
	 * changes.
	 *
	 * `pc`-style operand reads go through this too: instruction bytes are at
	 * the same linear address the fetch used.
	 */
	uint64_t lin = cpu.eip + (uint64_t)g_sregs.cs.base;

	return lin;
}

static uint16_t rd16(uint64_t a)
{
	return (uint16_t)(mem_rd(a) | (mem_rd(a + 1) << 8));
}

static uint32_t rd32(uint64_t a)
{
	return (uint32_t)rd16(a) | ((uint32_t)rd16(a + 2) << 16);
}


/* Instruction fetch address, 32 bits. Truncating to 16 bits made a payload above
 * 0xFFFF wrap into low memory and "execute zeroes"; the shim runs flat segments,
 * so the full 32-bit value is the right one in every mode it models. */
/*
 * The linear address of the instruction being decoded.
 *
 * Instruction *operands* live at linear addresses, not at CS offsets. Those two
 * are the same number for every payload before milestone 12 (flat, base 0),
 * which is exactly why this was wrong for so long without anything noticing:
 * firmware resets with CS.base = 0xFFFF0000, so an EIP-relative operand fetch
 * read 4 GiB of nothing and decoded zeroes as pending opcodes.
 */
static uint64_t at(void)
{
	return lin_at();
}

/*
 * FAKEKVM_TRACE=1 prints every instruction the shim executes, with its linear
 * address and the bytes at it. It is the cheapest way to find out where the
 * interpreter and the guest disagree -- three separate decode bugs in milestone
 * 12 were found by reading this trace against an objdump of the payload, and
 * none of them produced an error message of their own.
 */
static int g_trace_all;

static void trace_instr(void)
{
	if (!g_trace_all)
		return;
	fprintf(stderr, "  exec lin=%08llx op=%02x  %02x %02x %02x %02x %02x %02x %02x %02x\n",
		(unsigned long long)lin_at(), host_byte(lin_at()), host_byte(lin_at()+1),
		host_byte(lin_at()+2), host_byte(lin_at()+3), host_byte(lin_at()+4),
		host_byte(lin_at()+5), host_byte(lin_at()+6), host_byte(lin_at()+7),
		host_byte(lin_at()+8));
}

static uint8_t fetch8(void)
{
	uint8_t v = host_byte(lin_at());

	return v;
}

/*
 * Point the interpreter at a linear target, which is what a branch instruction
 * computes.
 *
 * cpu.eip is region-relative, so a linear target is only usable after
 * subtracting the region it lands in. The reset vector is a segment with base
 * 0xFFFF0000 whose offset is the low 16 bits, so a jump from there lands at
 * linear 0xFFFF0000 + offset -- inside the ROM, not at the offset alone.
 * Assigning the linear value straight to EIP made OVMF's second instruction
 * jump to EIP 0x10001, i.e. linear 0x00010001 in RAM.
 */
static void set_eip_linear(uint64_t lin)
{
	/*
	 * `lin` is a *linear* address: what a branch computes, and what every
	 * other address in this interpreter means. EIP is an offset inside CS,
	 * so the segment base comes off here.
	 *
	 * Both of the other possibilities were tried and both were wrong in a
	 * way that looked like a decode bug: treating the argument as an offset
	 * (adding the base) put a flat payload's branch 4 GiB high, and
	 * subtracting nothing but keeping a 32-bit EIP could not follow firmware
	 * past 4 GiB at all. There is exactly one definition and it is this one.
	 */
	cpu.eip = lin - (uint64_t)g_sregs.cs.base;
}

static void advance(int n)
{
	/* 32-bit everywhere. Masking to 16 bits outside 32-bit code wrapped a
	 * payload running above 0xFFFF back into low memory, which looked like
	 * "executes zeroes" for hours. Real 16-bit segments are 64 KiB, but our
	 * payloads run flat, and a wrap that hides a bad address is worse than a
	 * fault that shows it. */
	cpu.eip += n;
}

/* ================================================== descriptors and tables */

static int read_descriptor(uint64_t table_gpa, unsigned index,
			   struct kvm_segment *out)
{
	uint64_t gpa = table_gpa + (uint64_t)index * 8;
	uint8_t d[8];
	int i;

	for (i = 0; i < 8; i++)
		d[i] = host_byte(gpa + (uint64_t)i);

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

/*
 * Would enabling paging right now give us a usable long-mode setup? This is
 * where the classic ordering bug shows up: EFER.LME without CR4.PAE, or CR0.PG
 * with a CR3 that does not point at a present PML4. Real hardware raises #GP
 * there; so do we, so the VMM sees the same failure it would on KVM.
 */
static int long_mode_ready(void)
{
	uint64_t pml4e;

	if (!(g_sregs.cr4 & (1u << 5)))   /* CR4.PAE */
		return 0;
	if (!(g_sregs.efer & 0x100))      /* EFER.LME */
		return 0;
	if (!(g_sregs.cr0 & (1u << 31)))  /* CR0.PG */
		return 0;
	if (!(g_sregs.cr0 & 1))           /* CR0.PE */
		return 0;

	pml4e = host_rd32(g_sregs.cr3) |
		((uint64_t)host_rd32(g_sregs.cr3 + 4) << 32);
	return (pml4e & 1) != 0;
}

/* Does the guest have a present IDT gate for this vector? A real CPU checks
 * this before delivering a fault; so do we. */
static unsigned gate_size(void)
{
	return cpu.lm ? IDT_GATE_LONG : IDT_GATE_LEGACY;
}

static int guest_has_gate(unsigned vec)
{
	uint64_t gpa;

	if (!g_idt_valid)
		return 0;
	if ((uint64_t)vec * gate_size() + gate_size() >
	    (uint64_t)g_idt_limit + 1)
		return 0;
	gpa = g_idt_base + (uint64_t)vec * gate_size();
	return (host_byte(gpa + 5) & 0x80) != 0;
}

/* Gate target address: the offset fields live in different places per mode. */
static uint64_t gate_offset(unsigned vec)
{
	uint64_t gpa = g_idt_base + (uint64_t)vec * gate_size();
	uint32_t lo = host_rd16(gpa) | ((uint32_t)host_rd16(gpa + 6) << 16);

	if (gate_size() == IDT_GATE_LONG)
		return (uint64_t)lo | ((uint64_t)host_rd32(gpa + 8) << 32);
	return lo;
}

/*
 * 16-bit operand support. The MBR boot image runs 16-bit code that does what
 * every boot sector does: set up AX/DS/SP, then switch modes. The shim tracks
 * the operand-size prefix (0x66) rather than reinterpreting every opcode in
 * 16-bit mode: in a flat 16-bit segment with base 0 the difference is only which
 * half of the register an immediate lands in, and which width the stack uses.
 */
static int g_opsize16;
/*
 * Address-size override (0x67). Real-mode code uses it to reach memory above
 * 64 KiB: without the prefix the addressing registers are 16-bit and a
 * displacement is 16 bits, so nothing past 0xFFFF is addressable at all. A
 * bootloader reading an ACPI table at 0xE0000 has to use it, and the shim
 * treated the prefix as an unknown opcode.
 */
static int g_addr32;      /* a 0x67 was seen; applies to the next decode */
static int g_prefix67;    /* deferred: set now, folded in by the next step() */

/*
 * Is the current instruction's operand 32 bits wide?
 *
 * The 0x66 prefix *toggles* the width away from the code segment's default, so
 * this is not simply g_opsize16. In 16-bit code (real mode, cpu.db == 0) no
 * prefix means 16-bit and 0x66 means 32; in 32-bit code it is the other way
 * round. Reading g_opsize16 directly and calling that "32-bit" is what made
 * `66 83 c6 10` -- add esi, 16 -- do a 16-bit add and silently truncate a scan
 * pointer.
 */
static int opsize32(void)
{
	return cpu.db ? !g_opsize16 : g_opsize16;
}
static int g_addrsize32;

static uint16_t imm16_at(uint32_t pc)
{
	return (uint32_t)(mem_rd(pc) | (mem_rd((uint32_t)(pc + 1)) << 8));
}

/*
 * Byte registers. ModRM register numbers 0-3 are AL/CL/DL/BL and 4-7 are
 * AH/CH/DH/BH -- the high halves of AX/CX/DX/BX, not SP/BP/SI/DI. A UART driver
 * saves the byte it is about to send in AH while it polls LSR in AL (`mov ah, al`
 * ... `mov al, ah`), so getting this wrong loses the character.
 */
static uint32_t get_r8(int r)
{
	if (r < 4)
		return cpu.gpr[r] & 0xFF;
	return (cpu.gpr[r - 4] >> 8) & 0xFF;
}

static void set_r8(int r, uint32_t v)
{
	v &= 0xFF;
	if (r < 4)
		cpu.gpr[r] = (cpu.gpr[r] & 0xFFFFFF00u) | v;
	else
		cpu.gpr[r - 4] = (cpu.gpr[r - 4] & 0xFFFF00FFu) | (v << 8);
}

static void gpr_set16(int r, uint16_t v) { cpu.gpr[r] = (cpu.gpr[r] & 0xFFFF0000u) | v; }
static uint16_t gpr_get16(int r) { return (uint16_t)cpu.gpr[r]; }

/* ================================================================== 32-bit stack */

static void lm_wr(uint64_t addr, uint64_t v, int bytes);
static uint64_t lm_rd(uint64_t gpa, int n);
#define LM_R_PRE(n) cpu.gpr64[(n) & 0xF]

static void push32(uint32_t v)
{
	/*
	 * Always four bytes, and never influenced by a pending 0x66: the
	 * prefix belongs to the instruction that is pushing, and its `ret` has
	 * no prefix of its own to read the value back with.
	 *
	 * In long mode the stack pointer lives in gpr64[] -- the register the
	 * long-mode `ret` reads -- so pushing through cpu.gpr[R_SP] here would
	 * move a register nothing else in that mode looks at, and the return
	 * address would land at whatever address the 32-bit file still held.
	 */
	if (cpu.lm) {
		LM_R_PRE(R_SP) -= 4;
		lm_wr(LM_R_PRE(R_SP), v, 4);
		return;
	}
	cpu.gpr[R_SP] -= 4;
	host_wr32(g_region_gpa + cpu.gpr[R_SP], v);
}

static uint32_t pop32(void)
{
	uint32_t v;

	if (cpu.lm) {
		v = (uint32_t)lm_rd(LM_R_PRE(R_SP), 4);
		LM_R_PRE(R_SP) += 4;
		return v;
	}
	v = host_rd32(g_region_gpa + cpu.gpr[R_SP]);
	cpu.gpr[R_SP] += 4;
	return v;
}

/* ================================================================ execution */

enum step_result {
	STEP_CONTINUE = 0,
	STEP_HLT      = 1,
	STEP_IO_OUT   = 2,
	STEP_SHUTDOWN = 3,
	STEP_FAULT    = 4,
	STEP_MMIO_READ  = 5,
	STEP_MMIO_WRITE = 6,
	STEP_IO_IN      = 7,
	STEP_INVALID  = -1,
};

/*
 * I/O and MMIO state for the *current* exit. Real KVM fills struct kvm_run and
 * resumes the vCPU on the next KVM_RUN; the shim does the same, so the values the
 * VMM wrote into the exit area are picked up when fake_run() is entered again.
 */
static int      g_io_in_reg = -1;    /* GPR to load from an IN exit          */
static int      g_io_in_target;      /* GPR the IN writes into               */
static int      g_io_width = 1;      /* 1, 2 or 4 bytes                      */
static int      g_mmio_reg_src = -1; /* GPR an MMIO write takes its data from */
static int      g_mmio_reg = -1;     /* GPR to load from an MMIO read exit   */
static uint64_t g_mmio_addr;
static int      g_mmio_len;
static uint16_t g_io_port;        /* port of the current IN/OUT exit      */
static uint64_t g_efer;           /* IA32_EFER: LME/LMA live here         */
/*
 * Set by the long-mode decoder before an I/O exit.
 *
 * The 32-bit path moves data through cpu.gpr[]; long mode uses cpu.gpr64[].
 * Returning a value into the wrong file is the kind of bug that shows up as
 * "the guest printed nothing" three layers away, so the choice is explicit.
 */
static int      lm_io_is_64bit;
/*
 * Segment bases for real-mode addressing.
 *
 * g_sregs holds selectors, which is what the VMM reads back, but a real-mode
 * operand is addressed through DS (or SS for BP-based forms) and their bases are
 * not zero. OVMF runs its reset path with DS = SS = 0xF000 and loads its GDT
 * descriptor from a low-RAM physical address via that base; reading it flat
 * lands in the middle of the code image and yields a limit of 0.
 */
static uint64_t g_ds_base, g_ss_base, g_es_base;

/*
 * The CPUID table, filled in when the VMM asks for KVM_GET_SUPPORTED_CPUID.
 *
 * Executing CPUID has to give the same answers as that call, or the guest sees a
 * vendor string from one place and a feature mask from another. Storing the
 * entries once and reading them from both is the only way to keep them honest.
 */
#define FAKE_CPUID_MAX 32
static struct kvm_cpuid_entry2 g_cpuid_entries[FAKE_CPUID_MAX];
static unsigned g_cpuid_nent;

static void cpuid_execute(void)
{
	uint32_t leaf = (uint32_t)cpu.gpr[0];


	uint32_t sub = (uint32_t)cpu.gpr[1];
	unsigned i;

	for (i = 0; i < g_cpuid_nent; i++) {
		struct kvm_cpuid_entry2 *e = &g_cpuid_entries[i];
		int match;

		if (e->function != leaf)
			continue;
		/*
		 * The first entry for a leaf is the un-indexed answer; only
		 * entries flagged as indexed are selected by ECX.
		 */
		match = (e->flags & KVM_CPUID_FLAG_SIGNIFCANT_INDEX)
			? (e->index == sub) : 1;
		if (match) {
			cpu.gpr[0] = e->eax;
			cpu.gpr[3] = e->ebx;
			cpu.gpr[1] = e->ecx;
			cpu.gpr[2] = e->edx;
			return;
		}
	}
	/* Unsupported leaf: zero, which is what KVM reports. */
	cpu.gpr[0] = cpu.gpr[1] = cpu.gpr[2] = cpu.gpr[3] = 0;
}
/*
 * The last segment-override prefix, if any: 0 none, 1 ES, 2 CS, 3 SS, 4 DS.
 *
 * The prefix is not decoration. OVMF's reset path loads its GDT with
 * `2e 66 0f 01 17` -- a CS override -- because the descriptor lives at a
 * *code-segment* offset while DS points elsewhere. Ignoring the prefix reads DS
 * instead, gets a limit of zero, and the very next far jump faults with #GP(13).
 */
static int g_seg_override;
static uint64_t g_tsc;            /* rdtsc: a counter, not a clock        */

/* Is [addr, addr+len) inside the RAM the VMM registered? Anything else is a
 * device window, which on real KVM leaves the vCPU as KVM_EXIT_MMIO. */
static int in_ram(uint64_t addr, unsigned len)
{
	return region_for(addr, len) != NULL;
}

/* ================================================== operand decoding (32-bit) */

/*
 * Decode the ModRM byte at `pc` for an operand that lives in memory. Supports
 * what real code emits for our guests: [disp32], [reg+disp8], [reg+disp32] and
 * the SIB form [disp32] that GNU as uses for absolute addresses. Returns the
 * instruction length in *len, and -1 for anything else (index*scale forms are
 * legal but no payload needs them, and guessing there would be worse than
 * stopping).
 */
/*
 * pc points at the opcode byte that owns the ModRM, so the ModRM is at pc + 1
 * and *len is the instruction length counted from pc.
 *
 * SIB bytes are decoded rather than rejected. The payload's own stack reads --
 * `movzwl 2(%esp)`, `movl (%esp)` -- are SIB-encoded (ModRM rm = 4, SIB base =
 * esp), and a decoder that bails on them cannot print a single event.
 */
/*
 * 32-bit addressing, used when 0x67 is in effect (and, in protected mode, by
 * the existing path below). Split out so the 16-bit real-mode rules and the
 * 32-bit ones do not have to share a branch: they disagree about what rm means
 * for every value, and a shared branch is how one of them gets it wrong.
 *
 *    mod=00 rm=5     [disp32], no base
 *    mod=00 otherwise [reg] (rm=4 means a SIB follows instead)
 *    mod=01           [reg] + disp8
 *    mod=10           [reg] + disp32
 */
static int decode_mem_operand32(uint32_t pc, uint8_t modrm, int mod, int rm,
				uint32_t pos, uint32_t *addr, int *len)
{
	if (rm == 4) {                          /* SIB follows */
		uint8_t sib = mem_rd(pos);
		int base = sib & 7;
		int index = (sib >> 3) & 7;
		int scale = sib >> 6;
		int32_t disp = 0;
		uint32_t v;

		pos++;
		if (mod == 0 && base == 5) {
			disp = (int32_t)host_rd32(g_region_gpa + pos);
			pos += 4;
			v = 0;
		} else {
			v = (uint32_t)cpu.gpr[base];
		}
		if (index != 4)
			v += (uint32_t)cpu.gpr[index] << scale;
		if (mod == 1) {
			disp += (int32_t)(int8_t)mem_rd(pos);
			pos += 1;
		} else if (mod == 2) {
			disp += (int32_t)host_rd32(g_region_gpa + pos);
			pos += 4;
		}
		*addr = v + (uint32_t)disp;
		*len = (int)(pos - (uint32_t)pc);
		return 0;
	}

	if (mod == 0) {
		if (rm == 5) {
			*addr = host_rd32(g_region_gpa + pos);
			*len = 6;
		} else {
			*addr = (uint32_t)cpu.gpr[rm];
			*len = 2;
		}
		return 0;
	}
	if (mod == 1) {
		*addr = (uint32_t)cpu.gpr[rm] +
			(uint32_t)(int32_t)(int8_t)mem_rd(pos);
		*len = 3;
		return 0;
	}
	*addr = (uint32_t)cpu.gpr[rm] + host_rd32(g_region_gpa + pos);
	*len = 6;
	(void)modrm;
	return 0;
}

static int decode_mem_operand(uint32_t pc, uint32_t *addr, int *reg,
			      int *len)
{
	uint8_t modrm = mem_rd((uint32_t)(pc + 1));
	int mod = modrm >> 6;
	int rm = modrm & 7;
	uint32_t pos = (uint32_t)(pc + 2);      /* first byte after ModRM */

	*reg = (modrm >> 3) & 7;
	if (mod == 3)
		return -1;                      /* register form, not memory */

	/*
	 * 32-bit addressing selected by the 0x67 prefix. The encoding is the
	 * 32-bit one regardless of the code segment's default size -- that is
	 * the whole point of the prefix -- which is why this is checked before
	 * the cpu.pm branches below rather than folded into them.
	 */
	if (g_addr32) {
		g_addr32 = 0;
		return decode_mem_operand32(pc, modrm, mod, rm, pos, addr, len);
	}

	if (rm == 4) {                          /* SIB follows */
		uint8_t sib = mem_rd(pos);
		int base = sib & 7;
		int index = (sib >> 3) & 7;
		int scale = sib >> 6;
		int32_t disp = 0;
		uint32_t v;

		pos++;
		if (mod == 0 && base == 5) {
			disp = (int32_t)host_rd32(g_region_gpa + pos);
			pos += 4;               /* [index*scale + disp32] */
			v = 0;
		} else {
			v = cpu.gpr[base];
		}
		if (index != 4)                 /* 4 is the "no index" encoding */
			v += cpu.gpr[index] << scale;
		if (mod == 1) {
			disp += (int32_t)(int8_t)mem_rd(pos);
			pos += 1;
		} else if (mod == 2) {
			disp += (int32_t)host_rd32(g_region_gpa + pos);
			pos += 4;
		}
		*addr = v + (uint32_t)disp;
		*len = (int)(pos - (uint32_t)pc);
		return 0;
	}

	if (mod == 0) {
		/* 32-bit addressing (any protected-mode payload): rm 0-3 and 6-7
		 * are [reg] with no displacement, rm 5 is [disp32] with no base.
		 * Treating rm != 5 as invalid was harmless only because every
		 * payload so far used the absolute form -- the moment a helper
		 * said `mov ecx, [edi]` the shim called it an unknown opcode.
		 * Real-mode code keeps the old rule: there rm 5 is [di] and the
		 * absolute form is rm 6. */
		if (cpu.pm) {
			if (rm == 5) {
				*addr = host_rd32(g_region_gpa + pos);
				*len = 6;
			} else {
				*addr = (uint32_t)cpu.gpr[rm];
				*len = 2;
			}
			return 0;
		}
		/*
		 * 16-bit addressing with mod=00 has one absolute form and it is
		 * rm=6, not rm=5: `mov [0x7df6], imm8` assembles to C6 06 F6 7D.
		 * rm=5 is [di], a base register with no displacement. Rejecting
		 * rm != 5 here meant the direct-address form -- the one a 16-bit
		 * assembly programmer reaches for first -- was reported as an
		 * unsupported opcode.
		 *
		 * `len` is the count from the ModRM byte to the end of the
		 * operand, so the direct form (ModRM + disp16) is 3, not 6. Six
		 * is the 32-bit disp32 form's length and silently swallowed the
		 * two bytes of the immediate after it.
		 */
		if (rm == 6) {
			*addr = host_rd16(g_region_gpa + pos);
			*len = 4;       /* opcode + ModRM + disp16 */
			return 0;
		}
		if (rm > 3)
			return -1;
		*addr = (uint32_t)gpr_get16(rm);
		*len = 2;               /* opcode + ModRM */
		return 0;
	}
	if (mod == 1) {
		*addr = (cpu.pm ? (uint32_t)cpu.gpr[rm]
			       : (uint32_t)gpr_get16(rm)) +
			(uint32_t)(int32_t)(int8_t)mem_rd(pos);
		*len = 3;               /* opcode + ModRM + disp8 */
		return 0;
	}
	/*
	 * mod=2 is a displacement, and its width follows the *addressing* size,
	 * not the operand size: disp16 in real mode, disp32 in 32-bit
	 * protected mode. Using disp16 unconditionally consumed two bytes too
	 * few in protected mode, which is a decoder that reads the next
	 * instruction halfway through this one.
	 */
	if (cpu.pm) {
		*addr = (uint32_t)cpu.gpr[rm] + host_rd32(g_region_gpa + pos);
		*len = 6;       /* opcode + ModRM + disp32 */
		return 0;
	}
	*addr = (uint32_t)gpr_get16(rm) + host_rd16(g_region_gpa + pos);
	*len = 4;               /* opcode + ModRM + disp16 */
	return 0;
}

/* A 32-bit load/store that turns into an MMIO exit when the address is outside
 * the registered RAM. That distinction is the whole point: a device window looks
 * like memory to the guest, but the VMM resolves it with KVM_EXIT_MMIO. */
static uint32_t load32(uint32_t addr)
{
	return host_rd32(addr);         /* only called when in_ram() said so */
}

/* Enough flags for the compare-and-branch pairs our payloads use (jb/ja/jae).
 * The operands are the *truncated* widths, so an 8-bit compare must call this
 * with values already masked to 8 bits -- otherwise `cmp al, imm8` sees a stale
 * high half and branches the wrong way. */
static void cpu_cmp(uint32_t a, uint32_t b)
{
	cpu.zf = (a == b);
	cpu.cf = (a < b);
	cpu.sf = ((int32_t)(a - b) < 0);
	cpu.of = (((a ^ b) & (a ^ (a - b))) >> 31) & 1;
}

static void raise_fault(int vec, uint64_t error)
{
	g_fault_vec = vec;
	g_fault_error = error;
}

/*
 * Far jump. `pc` is the linear address of the instruction's *first byte*, so
 * the operand offsets are always relative to it -- and for the 0x66 form that
 * byte is the prefix, not the EA.
 *
 * The distinction is not cosmetic: reading the selector at pc+5 for the prefixed
 * form (instead of pc+6) ran one byte short, so every 66 EA far jump saw
 * "selector 0" and raised #GP(0). That looks exactly like a broken descriptor
 * table, and cost an hour of hunting in the GDT.
 */
static enum step_result do_ljmp_at(uint32_t pc, int prefixed)
{
	uint32_t target;
	uint16_t sel;
	struct kvm_segment d;


	/*
	 * A far jump *within* 32-bit code was originally refused, on the grounds
	 * that no payload needed it and a wrong offset width would mis-execute
	 * silently. Firmware needs it constantly: it is how OVMF calls into a
	 * compatibility segment and back. The width now comes from the operand
	 * size rather than the mode, so the reason for refusing it is gone.
	 */

	if (prefixed) {
		/* 66 EA off32:sel16 -- prefix, opcode, 4-byte offset, selector. */
		target = rd32((uint32_t)(pc + 2));
		sel = rd16((uint32_t)(pc + 6));
	} else {
		/*
		 * EA off16:sel16 in 16-bit code, EA off32:sel16 in 32-bit code.
		 * The offset width follows D, not the absence of a prefix --
		 * reading a 32-bit far jump as off16 takes the selector from the
		 * middle of the offset and the jump faults with #GP on a
		 * descriptor nobody loaded.
		 */
		target = cpu.db ? rd32((uint32_t)(pc + 1))
				: rd16((uint32_t)(pc + 1));
		sel = rd16((uint32_t)(pc + (cpu.db ? 5 : 3)));
	}

	/*
	 * A far jump that faults is the single most confusing failure this
	 * interpreter produces: the guest reports #GP(13) with an error code
	 * that looks like a selector, and the cause is usually that lgdt
	 * recorded a base or limit the jump can never satisfy. Printing the
	 * table state at the moment of the fault costs one getenv() and turns
	 * a session of guesswork into one line.
	 */
	if (!g_gdt_valid || sel == 0 || sel + 7 > g_gdt_limit) {
		if (getenv("FAKEKVM_LJMP_DBG"))
			fprintf(stderr, "ljmp: sel=%04x gdt_valid=%d base=%x lim=%x\n",
				sel, g_gdt_valid, (unsigned)g_gdt_base,
				(unsigned)g_gdt_limit);
		advance(prefixed ? 8 : 5);
		raise_fault(13, sel);
		return STEP_FAULT;
	}
	read_descriptor(g_gdt_base, sel >> 3, &d);
	/*
	 * An L=1 code descriptor is the *point* of this instruction when the
	 * firmware trampolines into long mode: OVMF's GDT has a 64-bit code
	 * segment at index 7 and its 32-bit stage jumps to it with `ea`. So L
	 * is allowed, and it switches the interpreter to the long-mode decoder
	 * rather than being rejected.
	 */
	if (!d.present || !d.s || !(d.type & 0x08)) {
		if (getenv("FAKEKVM_LJMP_DBG"))
			fprintf(stderr, "ljmp: desc present=%d s=%d l=%d type=%x sel=%04x "
				"gdt_base=%llx idx=%u\n", d.present, d.s, d.l, d.type,
				sel, (unsigned long long)g_gdt_base, sel >> 3);
		advance(prefixed ? 8 : 5);
		raise_fault(13, sel);
		return STEP_FAULT;
	}

	/*
	 * The jump is what actually loads the new CS: base, limit and D bit
	 * replace the old segment cache. Leaving them stale made the jump into
	 * the ROM land at the *previous* base -- inside the 64 KiB reset window
	 * but past the end of a 4 KiB image -- and the fetch there was reported
	 * as "outside any region" while the guest was executing good code.
	 */
	g_sregs.cs.base = d.base;
	g_sregs.cs.limit = d.limit;
	g_sregs.cs.selector = sel;
	g_sregs.cs.db = d.db ? 1 : 0;
	g_sregs.cs.l = d.l ? 1 : 0;
	cpu.db = d.db ? 1 : 0;
	cpu.pm = 1;
	/*
	 * Entering long mode hands execution from the 32-bit decoder to the
	 * long-mode one, and those two decoders keep separate register files --
	 * cpu.gpr[] and cpu.gpr64[]. They are two views of one set of physical
	 * registers, so the values have to carry across the boundary.
	 *
	 * Without this, `mov eax, 0xfffffd60` (the address of the pseudo-
	 * descriptor OVMF's CPU_THEN_64BIT path is about to load with lidt)
	 * lands in cpu.gpr[] and the first long-mode instruction reads zero
	 * from cpu.gpr64[]. The firmware then loads an IDT from address 0x0 and
	 * jumps into it, which surfaces many instructions later as a fault on
	 * data that looks like code.
	 *
	 * Only the transition needs this. While execution stays on one side of
	 * it, the other file is stale by construction and nothing reads it.
	 */
	if (d.l && !cpu.lm) {
		int i;

		for (i = 0; i < 8; i++)
			cpu.gpr64[i] = cpu.gpr[i];
		/* R8-R15 do not exist before the transition; leave them at 0. */
	} else if (!d.l && cpu.lm) {
		int i;

		for (i = 0; i < 8; i++)
			cpu.gpr[i] = (uint32_t)cpu.gpr64[i];
	}
	cpu.lm = d.l ? 1 : 0;
	set_eip_linear((uint64_t)d.base + target);
	return STEP_CONTINUE;
}

/* The common case: the instruction starts at EIP. */
static enum step_result do_ljmp(int prefixed)
{
	return do_ljmp_at(lin_at(), prefixed);
}

/*
 * lidt, in the three encodings we meet:
 *   0F 01 1E disp16   -- real mode / 16-bit operand (NASM picks this)
 *   0F 01 1D disp32   -- 32-bit operand (GNU as picks this in 32-bit mode)
 *   66 0F 01 1D disp32 -- explicit 16-bit pseudo-descriptor, 32-bit address
 * `op_pc` is the address of the 0F byte so the prefixed form can reuse it.
 */
static enum step_result do_lidt_at(uint32_t op_pc, int disp32, int len)
{
	uint32_t operand;

	operand = disp32 ? rd32((uint32_t)(op_pc + 3))
			 : rd16((uint32_t)(op_pc + 3));
	g_idt_limit = rd16((uint16_t)operand);
	/* In long mode the pseudo-descriptor is 10 bytes: 16-bit limit followed by
	 * a 64-bit base. Reading only 32 bits there would silently truncate. */
	g_idt_base = (cpu.lm && disp32)
			     ? ((uint64_t)rd32((uint32_t)(operand + 2)) |
				((uint64_t)rd32((uint32_t)(operand + 6)) << 32))
			     : rd32((uint32_t)(operand + 2));
	g_idt_valid = 1;
	cpu.eip += len;
	if (!cpu.db && !cpu.lm)
		cpu.eip &= 0xFFFF;
	return STEP_CONTINUE;
}

/*
 * A conditional branch, chosen from the low four bits of the Jcc opcode.
 *
 * `cond` is (opcode - 0x70). Bit 0 is the sense ("negate"), bits 1-3 select the
 * condition itself: 0 overflow, 1 carry, 2 zero, 3 carry-or-zero, 4 sign,
 * 5 parity (treated as not-set: no payload or firmware here tests it), 6
 * less-than (SF != OF), 7 less-or-equal.
 */
static int jcc_taken(int cond)
{
	int taken;

	switch (cond >> 1) {
	case 0: taken = cpu.of; break;
	case 1: taken = cpu.cf; break;
	case 2: taken = cpu.zf; break;
	case 3: taken = cpu.cf || cpu.zf; break;
	case 4: taken = cpu.sf; break;
	case 5: taken = 0; break;               /* parity: never modelled */
	case 6: taken = (cpu.sf != cpu.of); break;
	case 7: taken = cpu.zf || (cpu.sf != cpu.of); break;
	default: taken = 0; break;
	}
	return (cond & 1) ? !taken : taken;
}

static enum step_result jcc_rel8(int cond)
{
	uint64_t lin = lin_at();
	int8_t rel = (int8_t)host_byte(lin + 1);

	if (jcc_taken(cond))
		set_eip_linear(lin + 2 + (int64_t)rel);
	else
		advance(2);
	return STEP_CONTINUE;
}

/*
 * `mov Sreg, r/m16`, for the base bookkeeping only.
 *
 * The shared 8E case still does the store through set_seg(); this runs first so
 * the flat-segment bases can be derived from the selector, which is what real
 * mode does (selector = base >> 4).
 */
static void seg_load16(void)
{
	uint8_t modrm = host_byte(lin_at() + 1);
	int seg = (modrm >> 3) & 7;
	uint16_t sel;

	if ((modrm & 0xC0) != 0xC0)
		return;
	sel = (uint16_t)(cpu.gpr[modrm & 7] & 0xFFFF);
	switch (seg) {
	case 0: g_es_base = (uint64_t)sel << 4; break;
	case 2: g_ss_base = (uint64_t)sel << 4; break;
	case 3: g_ds_base = (uint64_t)sel << 4; break;
	default: break;
	}
}

/*
 * Effective address of a 16-bit ModRM operand.
 *
 * 16-bit addressing is a different table from 32-bit: eight r/m values name
 * pairs of registers (BX+SI, BX+DI, BP+SI, ...), ModRM 110 with mod=00 is a bare
 * disp16, and there is no SIB. Treating a 16-bit operand as 32-bit addressing
 * reads the wrong bytes without failing, which is the worst kind of wrong -- it
 * is how `66 0f 01 17` (lgdt [bx]) was first decoded as something else entirely.
 *
 * Returns the group (reg field, /0../7) through *ext and the operand/result
 * address through *addr. Total instruction length comes back through *len.
 */
static int modrm16(uint64_t pc, int *ext, int *rm_is_reg, int *rm,
		   uint64_t *addr, int *len)
{
	uint8_t m = host_byte(pc);
	int mod = m >> 6, reg = (m >> 3) & 7, r = m & 7;
	uint64_t base = 0;
	int has_base = 0;
	int disp = 0;
	uint64_t addr_base = 0;

	*ext = reg;
	*rm = r;
	*rm_is_reg = (mod == 3);
	if (mod == 3) {
		*addr = 0;
		*len = 1;
		return 0;
	}
	switch (r) {
	case 0: base = cpu.gpr[R_BX] + cpu.gpr[R_SI]; has_base = 1; break;
	case 1: base = cpu.gpr[R_BX] + cpu.gpr[R_DI]; has_base = 1; break;
	case 2: base = cpu.gpr[R_BP] + cpu.gpr[R_SI]; has_base = 1; break;
	case 3: base = cpu.gpr[R_BP] + cpu.gpr[R_DI]; has_base = 1; break;
	case 4: base = cpu.gpr[R_SI]; has_base = 1; break;
	case 5: base = cpu.gpr[R_DI]; has_base = 1; break;
	case 6:
		if (mod == 0) { base = host_rd16(pc + 1); disp = 2; }
		else { base = cpu.gpr[R_BP]; has_base = 1; }
		break;
	case 7: base = cpu.gpr[R_BX]; has_base = 1; break;
	}
	if (mod == 1) {
		base += (uint64_t)(int64_t)(int8_t)host_byte(pc + 1 + disp);
		disp += 1;
	} else if (mod == 2) {
		base += host_rd16(pc + 1 + disp);
		disp += 2;
	}
	if (!has_base && mod == 0 && r != 6)
		base = 0;
	/*
	 * 16-bit offsets wrap at 64 KiB and are relative to DS -- or to SS for
	 * the BP-based forms. Both bases are non-zero in OVMF's reset path, and
	 * treating them as flat reads low RAM while the firmware expects the
	 * F-segment (or the reverse).
	 */
	switch (g_seg_override) {
	case 1:  addr_base = g_es_base; break;
	case 2:  addr_base = (uint64_t)g_sregs.cs.base; break;
	case 3:  addr_base = g_ss_base; break;
	case 4:  addr_base = g_ds_base; break;
	default: /* no override: SS for the BP-based forms, DS otherwise */
		addr_base = (r == 2 || r == 3 || (r == 6 && mod != 0))
			    ? g_ss_base : g_ds_base;
		break;
	}
	g_seg_override = 0;
	*addr = (addr_base + (base & 0xFFFF)) & 0xFFFFFFFFu;
	*len = 1 + disp;
	return 0;
}

/*
 * lgdt/lidt as 16-bit code reaches them.
 *
 * The operand is a 6-byte pseudo-descriptor (16-bit limit, 24-bit base) at a
 * 16-bit address: ModRM 0x16 is "disp16", the only form below 1 MiB that has no
 * base register. Only the base and limit are recorded -- the descriptor bytes
 * themselves are read by the guest when it reloads a segment.
 */
/*
 * lgdt/lidt from 32-bit (or 64-bit) code: a 10-byte pseudo-descriptor at the
 * ModRM operand. Separate from do_desc16() because the widths differ -- limit is
 * still 16 bits, but the base is a full 32 bits of an 8-byte field, and reading
 * a 16-bit displacement where a 32-bit one belongs is the same class of bug that
 * cost a #GP in the 16-bit path.
 */
static enum step_result do_desc32(int is_idt)
{
	uint64_t pc = lin_at();     /* points at 0F */
	uint8_t m = host_byte(pc + 2);
	int mod = m >> 6, rm = m & 7;
	uint64_t operand;
	int len;

	if (mod == 3)
		return STEP_INVALID;
	/*
	 * The operand address is whatever the ModRM says, and so is the
	 * instruction's length. `0f 01 18` is `lidt [eax]` -- three bytes, no
	 * displacement -- and treating it as the disp32 form advances three
	 * bytes too far, straight into the middle of the next instruction.
	 */
	if (mod == 0 && rm == 5) {          /* [disp32] */
		operand = host_rd32(pc + 3);
		len = 7;
	} else if (mod == 0 && rm == 6 && !cpu.pm && !cpu.lm) {
		/*
		 * [disp16] -- the real-mode form, and the one GAS emits for a
		 * symbolic operand (`lidt idt_desc` assembles to 0F 01 1E + a
		 * 16-bit displacement). ModRM 0x1E is mod=00 rm=110, which in
		 * 16-bit addressing is an absolute disp16, not the [esi] the
		 * 32-bit rules would make of it. Decoding it as [esi] advanced
		 * the guest one byte short and resumed in the middle of the
		 * next instruction.
		 */
		operand = host_rd16(pc + 3);
		len = 5;
	} else {
		uint64_t ea = 0;
		int need_sib = (rm == 4), disp = 0;

		if (need_sib) {
			uint8_t sib = host_byte(pc + 3);
			int base = sib & 7, index = (sib >> 3) & 7;
			int ss = sib >> 6;

			disp = 1;
			if (index != 4)
				ea += (uint64_t)cpu.gpr[index] << ss;
			if (base == 5 && mod == 0) {
				ea += host_rd32(pc + 4);
				disp += 4;
			} else {
				ea += cpu.gpr[base];
			}
		} else {
			ea = cpu.gpr[rm];
		}
		if (mod == 1) {
			ea += (uint64_t)(int64_t)(int8_t)
			      host_byte(pc + 3 + disp);
			disp += 1;
		} else if (mod == 2) {
			ea += host_rd32(pc + 3 + disp);
			disp += 4;
		}
		operand = ea;
		len = 3 + disp;
	}
	{
		uint16_t limit = host_rd16(operand);
		/*
		 * In long mode the pseudo-descriptor is 10 bytes: a 16-bit
		 * limit and a full 64-bit base. Reading only 32 bits leaves a
		 * base of 0x00000000xxxxxxxx, and every gate lookup then
		 * inspects low RAM instead of the table the firmware built.
		 */
		uint64_t base = cpu.lm
			? ((uint64_t)host_rd32(operand + 2) |
			   ((uint64_t)host_rd32(operand + 6) << 32))
			: (uint64_t)host_rd32(operand + 2);

		if (is_idt) {
			g_idt_limit = limit;
			g_idt_base = base;
			g_idt_valid = 1;
		} else {
			g_gdt_limit = limit;
			g_gdt_base = base;
			g_gdt_valid = 1;
		}
	}
	advance(len);
	return STEP_CONTINUE;
}

static enum step_result do_desc32(int is_idt);

static enum step_result do_desc16(int is_idt)
{
	uint64_t pc = lin_at();     /* points at 0F */
	int ext, rm_is_reg, rm, len;
	uint64_t operand;
	uint16_t limit;
	uint32_t base;

	if (modrm16(pc + 2, &ext, &rm_is_reg, &rm, &operand, &len) < 0 ||
	    rm_is_reg)
		return STEP_INVALID;
	/*
	 * The descriptor is 6 bytes in 16-bit code: a 16-bit limit followed by a
	 * base. That base is *four* bytes wide here, not the three the original
	 * 286 encoding allowed -- OVMF writes ff ff fe b0 for 0xFFFFFEB0, and
	 * reading only three bytes gives 0x00FFFEB0, an address in empty low RAM
	 * whose "descriptor" is a page of zeroes. The far jump then faults with
	 * #GP on a GDT the firmware had just loaded correctly.
	 */
	limit = host_rd16(operand);
	base = host_rd32(operand + 2);
	if (is_idt) {
		g_idt_limit = limit;
		g_idt_base = base;
		g_idt_valid = 1;
	} else {
		g_gdt_limit = limit;
		g_gdt_base = base;
		g_gdt_valid = 1;
	}
	advance(2 + len);
	return STEP_CONTINUE;
}

static enum step_result do_lgdt_disp32(void)
{
	uint32_t pc = lin_at();   /* linear: operands are guest addresses */
	uint32_t operand = rd32((uint32_t)(pc + 3));

	g_gdt_limit = rd16((uint16_t)operand);
	g_gdt_base = rd32((uint32_t)(operand + 2));
	g_gdt_valid = 1;
	advance(7);
	return STEP_CONTINUE;
}

static enum step_result do_lgdt(void)
{
	uint32_t pc = lin_at();   /* linear: operands are guest addresses */
	/* A 16-bit operand that cannot reach the GDT means the segment base is not
	 * zero. The payloads here run with flat segments, so the small operand is
	 * the whole address; anything else is a modelling gap, not a guest bug --
	 * say so instead of pretending the descriptor table is empty. */
	uint16_t operand = rd16((uint32_t)(pc + 3));

	if (operand < 0x7C00) {
		fprintf(stderr,
			"fakekvm: lgdt operand 0x%04x is not a flat address; "
			"this shim only models base-0 segments\n", operand);
		return STEP_INVALID;
	}

	g_gdt_limit = rd16(operand);
	g_gdt_base = rd32((uint32_t)(operand + 2));
	g_gdt_valid = 1;
	advance(5);
	return STEP_CONTINUE;
}

/*
 * Ordering state for the interrupt hardware, mirroring the two rules the kernel
 * enforces: KVM_CREATE_IRQCHIP must precede the first vCPU, and KVM_CREATE_PIT2
 * ties the 8254 to an in-kernel PIC that must already exist.
 */
static int g_irqchip_created;
static int g_vcpu_created;
static int g_pit_created;
/* Instructions between timer interrupts, and a PIT counter for the period. */
static unsigned g_pit_count;
/*
 * The RFLAGS image pushed with an interrupt.
 *
 * Only bit 1 (the always-set bit) and IF matter to anything here; pushing a
 * truthful value keeps a handler that inspects RFLAGS from seeing nonsense.
 */
static int g_pit_rflags = 0x202;

/*
 * Legacy IRQ bookkeeping for KVM_IRQ_LINE.
 *
 * A device that interrupts the guest is only correct if it asks for the line at
 * the right moments, and "the guest got bytes" does not prove that: a polling
 * guest reads 0x60 without ever enabling the interrupt. Counting the raises
 * lets a test tell the two apart.
 */
static unsigned long g_irq_raised[32];
static unsigned g_irq_level_now;
static unsigned long g_kbd_irqs;
static unsigned long g_pic_eois;
static int g_irq_report_hooked;
void fakekvm_report_irqs(void);

static int g_prefix16;  /* a 66 prefix is pending for the next instruction */

/*
 * The 66 prefix is decoded once, here, instead of in every opcode handler: after
 * each instruction one pending prefix is folded into g_opsize16 and cleared. For
 * A0-A3 (no ModRM) the prefix must survive into the next call, hence the second
 * flag -- dropping it there made a 16-bit store clobber the availability index
 * with four bytes, which cost hours.
 */
/* ================================================ long mode (64-bit) ==========
 *
 * A 64-bit decoder, and why it had to be a second one.
 *
 * The shim modelled real mode and 32-bit protected mode, and for milestones 0-12
 * that was enough: every payload was ours and every one ran below 4 GiB. OVMF is
 * not. Its reset vector executes eleven instructions of 32-bit code and then
 * jumps into the DXE core -- a 64-bit PE/COFF image running above 4 GiB with a
 * REX-prefixed instruction stream. Widening the 32-bit decoder does not reach it:
 * `mov %rax, (%rsi)` is a different encoding, with four-bit register numbers and
 * RIP-relative addressing.
 *
 * Four rules keep this honest:
 *
 *   1. It is a separate path. step() dispatches on cpu.lm before the 32-bit
 *      switch, and it uses a separate register file (cpu.gpr64). No change here
 *      can alter a milestone 0-12 result, which matters because those are 174
 *      assertions on a decoder that has already been fixed six times.
 *   2. Unimplemented is an error, never a guess. Every unknown encoding returns
 *      STEP_INVALID, which prints the opcode, the linear address and the eight
 *      bytes around it. That trace found three decode bugs in milestone 12 and it
 *      is the only thing that makes a stream this large tractable.
 *   3. Flags are set by arithmetic, not just by cmp. The 32-bit path learned this
 *      the hard way: `and`/`or` left ZF at the previous comparison and a loop
 *      spun forever. Every ALU opcode here goes through lm_flags_*().
 *   4. Coverage follows OVMF, not the ISA manual. What is here is what DXE
 *      executes; anything else says so instead of pretending.
 */

static int lm_opsize16;      /* 0x66 in 64-bit mode: 16-bit operands */
/*
 * Number of REP-prefix bytes consumed before the opcode. The prefix loop
 * advances EIP past F2/F3, so `pc` is the opcode and the whole instruction
 * starts `g_lm_rep_len` bytes earlier. When a repeated string op finishes
 * it has to step over the prefix as well as the opcode; advancing one byte
 * would leave EIP on the opcode and re-run it with no REP at all.
 *
 * A repeated string op that still has count left must also resume in front
 * of the prefix rather than on the opcode, or the next decode sees a bare
 * instruction. That case is not handled yet -- see the note in
 * docs/OVMF-REQUIREMENTS.md -- because a bogus REP count is what the debug
 * path currently reaches it with.
 */
static int g_lm_rep_len;

static uint64_t lm_rd(uint64_t addr, int bytes)
{
	uint64_t v = 0;
	int i;

	for (i = bytes - 1; i >= 0; i--)
		v = (v << 8) | host_byte(addr + (uint64_t)i);
	return v;
}

/*
 * FAKEKVM_WATCH=<address>: report writes to one guest address.
 *
 * Finding the writer of a variable that never changes is otherwise a matter
 * of reading disassembly and guessing, and the guess is wrong often enough to
 * cost an hour each time.
 */
static int g_watch_on;
static uint64_t g_watch_addr;
static unsigned g_watch_hits;

static void lm_wr(uint64_t addr, uint64_t v, int bytes)
{
	int i;

	if (g_watch_on && addr <= g_watch_addr &&
	    g_watch_addr < addr + (uint64_t)bytes && g_watch_hits < 20) {
		g_watch_hits++;
		fprintf(stderr, "watch: write %llx <- %llx (%d bytes) at lin=%llx\n",
			(unsigned long long)addr, (unsigned long long)v, bytes,
			(unsigned long long)lin_at());
	}
	for (i = 0; i < bytes; i++)
		host_wr8(addr + (uint64_t)i, (uint8_t)(v >> (8 * i)));
}

static void lm_flags_logic(uint64_t r)
{
	cpu.zf = (r == 0);
	cpu.cf = 0;
}

static void lm_flags_sub(uint64_t a, uint64_t b)
{
	cpu.zf = (a == b);
	cpu.cf = (a < b);
}

static void lm_flags_add(uint64_t a, uint64_t b, uint64_t r)
{
	cpu.zf = (r == 0);
	cpu.cf = (r < a || r < b);
}

/* Register n of the 64-bit file, honouring REX.R/X/B extension. */
#define LM_R(n) cpu.gpr64[(n) & 0xF]

struct lm_rex {
	int w, r, x, b;
};

/*
 * ModRM decode in 64-bit mode.
 *
 * On return either *is_reg is set with *reg the register number, or *addr is the
 * effective address (RIP-relative and SIB included). *len counts the ModRM byte
 * and everything after it.
 */
static int lm_modrm(uint64_t pc, const struct lm_rex *rex, int *reg,
		    int *is_reg, uint64_t *addr, int *len, int imm_len)
{
	uint8_t modrm = host_byte(pc);
	int mod = modrm >> 6;
	int rm = (modrm & 7) | (rex->b << 3);
	int bytes = 1;

	*reg = ((modrm >> 3) & 7) | (rex->r << 3);
	if (mod == 3) {
		*is_reg = 1;
		*len = 1;
		return 0;
	}
	*is_reg = 0;
	if ((modrm & 7) == 4) {                 /* SIB */
		uint8_t sib = host_byte(pc + 1);
		int base = (sib & 7) | (rex->b << 3);
		int index = ((sib >> 3) & 7) | (rex->x << 3);
		int scale = sib >> 6;
		uint64_t v = 0;
		int64_t disp = 0;
		/*
		 * base == 101 with mod == 00 means "no base, disp32 follows",
		 * and *index* == 100 means "no index". Reading the index from
		 * the base bits instead makes `8B 04 25 <disp32>` -- the absolute
		 * addressing form `mov eax, [0x5000]` compiles to in 64-bit mode
		 * -- index RSP by RSP, which is a different address entirely.
		 */
		int no_base = (mod == 0 && (sib & 7) == 5);
		int no_index = (((sib >> 3) & 7) == 4) && !rex->x;

		bytes = 2;
		if (!no_base)
			v = LM_R(base);
		if (!no_index)
			v += LM_R(index) << scale;
		if (mod == 1) {
			disp = (int8_t)host_byte(pc + bytes);
			bytes += 1;
		} else if (mod == 2 || no_base) {
			disp = (int32_t)(uint32_t)lm_rd(pc + bytes, 4);
			bytes += 4;
		}
		*addr = v + (uint64_t)disp;
		*len = bytes;
		return 0;
	}
	if (mod == 0 && (modrm & 7) == 5) {     /* RIP-relative */
		int32_t disp = (int32_t)(uint32_t)lm_rd(pc + 1, 4);

		/*
		 * The base is the address of the *next instruction*, which
		 * includes any immediate that follows the ModRM. This routine
		 * cannot know that length, so it reports the displacement and
		 * lm_rip_fixup() applies it once the caller does. Baking the
		 * no-immediate length in here made `81 3d disp32 imm32`
		 * -- `cmpl $imm, disp32(%rip)` -- read four bytes into its own
		 * immediate, and OVMF's relocate self-check failed for exactly
		 * that reason.
		 */
		/*
		 * The base is the address of the next instruction, which is
		 * this instruction's length past its start. lm_modrm() sees
		 * only up to the end of the addressing form, so `imm_len` --
		 * the size of any immediate operand the encoding carries --
		 * closes the gap. `81 3d disp32 imm32` is the case that
		 * matters: without it the compare reads four bytes into its
		 * own immediate.
		 */
		*addr = pc + 5 + imm_len + (int64_t)disp;
		*len = 5;
		return 0;
	}
	*addr = LM_R(rm);
	if (mod == 1) {
		*addr += (uint64_t)(int64_t)(int8_t)host_byte(pc + 1);
		*len = 2;
	} else if (mod == 2) {
		*addr += (uint64_t)(int64_t)(int32_t)(uint32_t)lm_rd(pc + 1, 4);
		*len = 5;
	} else {
		*len = 1;
	}
	return 0;
}

static int lm_size(const struct lm_rex *rex)
{
	if (rex->w)
		return 8;
	return lm_opsize16 ? 2 : 4;
}

/* Mask to `bytes` significant bits, and the zero/sign extension rules. */
static uint64_t lm_mask(int bytes)
{
	return (bytes >= 8) ? ~0ull : ((1ull << (8 * bytes)) - 1);
}

/*
 * Byte-register operands in long mode.
 *
 * Without a REX prefix the byte encodings 4..7 name AH, CH, DH and BH --
 * the high halves of RAX..RBX -- not SPL, BPL, SIL and DIL. Reading index
 * 5 as "RBP" makes `or $0x40, %ch` overwrite the frame pointer with 0x60,
 * and the epilogue's `lea -0x28(%rbp), %rsp` then loads a stack pointer of
 * 0x38. The corruption is silent and surfaces much later as a return to
 * address 0.
 *
 * A REX prefix (even one that only sets .W) re-enables the plain
 * SPL/BPL/SIL/DIL meaning, which is why this needs the REX flags rather
 * than just the register number.
 *
 * Returns 1 and fills *hi when the operand is a high-byte register.
 */
static int lm_byte_high(const struct lm_rex *rex, int reg)
{
	return !rex->w && !rex->r && !rex->x && !rex->b && reg >= 4 && reg <= 7;
}

static uint8_t lm_byte_get(const struct lm_rex *rex, int reg)
{
	if (lm_byte_high(rex, reg))
		return (uint8_t)(LM_R(reg - 4) >> 8);
	return (uint8_t)LM_R(reg);
}

static void lm_byte_set(const struct lm_rex *rex, int reg, uint8_t v)
{
	if (lm_byte_high(rex, reg))
		LM_R(reg - 4) = (LM_R(reg - 4) & ~0xFF00ull) | ((uint64_t)v << 8);
	else
		LM_R(reg) = (LM_R(reg) & ~0xFFull) | v;
}

/* LMTRACE: 1 prints each long-mode instruction, 2 adds register state. */
static int g_lm_trace = -1;

/*
 * The REX byte of the instruction being decoded, published for
 * lm_load()/lm_store().
 *
 * Those two are called from every operand handler, and each would
 * otherwise need to know about the high-byte register rule -- which is
 * exactly the kind of detail that gets fixed in four places and missed in
 * the fifth. Setting it once, at the top of lm_step(), keeps the rule in
 * one place.
 */
static struct lm_rex g_lm_rex;

/*
 * Set when the instruction about to execute carried an F2/F3 REP prefix.
 *
 * The string I/O family needs it: a plain `outsb` inside a `loop` must leave
 * RCX alone, while `rep outsb` must consume it. Decrementing unconditionally
 * halved the count and printed every other character.
 */
static int g_lm_rep;

static uint64_t lm_load(int is_reg, int reg, uint64_t addr, int bytes)
{
	if (!is_reg)
		return lm_rd(addr, bytes);
	if (bytes == 1)
		return lm_byte_get(&g_lm_rex, reg);
	return LM_R(reg) & lm_mask(bytes);
}

/* A write through a register is zero-extended for 32-bit operands. */
static void lm_store(int is_reg, int reg, uint64_t addr, int bytes, uint64_t v)
{
	if (!is_reg) {
		lm_wr(addr, v, bytes);
		return;
	}
	if (bytes >= 8)
		LM_R(reg) = v;
	else
		LM_R(reg) = v & lm_mask(bytes);
}


/* ------------------------------------------------- control and descriptors */

/*
 * `mov Sreg, r/m16`.
 *
 * The interpreter keeps the segment registers in g_sregs because the VMM reads
 * them back through KVM_GET_SREGS, and because a far jump's target selector has
 * to be checked against the GDT the guest loaded. A load here does not consult
 * the GDT: this decoder models flat 64-bit segments, and the only thing a payload
 * observes is the selector it stored and, for CS, whether L was set.
 */
static enum step_result lm_mov_sreg(uint64_t pc, const struct lm_rex *rex)
{
	uint8_t modrm = host_byte(pc + 1);
	int seg = (modrm >> 3) & 7;
	int reg, is_reg, len;
	uint64_t addr, sel;

	if (lm_modrm(pc + 1, rex, &reg, &is_reg, &addr, &len, 0) < 0)
		return STEP_INVALID;
	sel = is_reg ? (LM_R((modrm & 7) | (rex->b << 3)) & 0xFFFF)
		     : lm_rd(addr, 2);
	switch (seg) {
	case 0: g_sregs.es.selector = (uint16_t)sel; break;
	case 1: g_sregs.cs.selector = (uint16_t)sel; break;
	case 2: g_sregs.ss.selector = (uint16_t)sel; break;
	case 3: g_sregs.ds.selector = (uint16_t)sel; break;
	case 4: g_sregs.fs.selector = (uint16_t)sel; break;
	case 5: g_sregs.gs.selector = (uint16_t)sel; break;
	default: return STEP_INVALID;
	}
	advance(1 + len);
	return STEP_CONTINUE;
}

/* `mov r/m64, Sreg` and `mov r32, crN` / `mov crN, r32`. */
static enum step_result lm_mov_cr(uint64_t pc, const struct lm_rex *rex, int to_cr)
{
	uint8_t modrm = host_byte(pc + 1);
	uint64_t src = LM_R((modrm & 7) | (rex->b << 3));
	uint32_t v = (uint32_t)src;

	switch ((modrm >> 3) & 7) {
	case 0:                    /* CR0 */
		if (to_cr) g_sregs.cr0 = (g_sregs.cr0 & ~0xFFFFFFFFull) | v;
		else src = g_sregs.cr0 & 0xFFFFFFFFull;
		break;
	case 3:                    /* CR3 */
		if (to_cr) g_sregs.cr3 = v;
		else src = g_sregs.cr3;
		break;
	case 4:                    /* CR4 */
		if (to_cr) g_sregs.cr4 = v;
		else src = g_sregs.cr4;
		break;
	case 8:                    /* CR8: task priority, keep it */
		break;
	default:
		return STEP_INVALID;
	}
	if (!to_cr)
		LM_R((modrm & 7) | (rex->b << 3)) = src;
	advance(3);
	return STEP_CONTINUE;
}

/*
 * rdmsr / wrmsr.
 *
 * Only one MSR changes behaviour here: EFER (0xC0000080), whose LME/LMA bits are
 * how a payload says it wants long mode. Everything else reads back as zero and
 * accepts a write silently, which is what real firmware expects of a machine with
 * no other feature.
 */
static enum step_result lm_msr(int write)
{
	uint32_t idx = (uint32_t)LM_R(R_CX);

	if (idx == 0xC0000080) {           /* EFER */
		if (write)
			g_efer = ((uint64_t)(uint32_t)LM_R(R_DX) << 32) |
				 (uint32_t)LM_R(0);
		else {
			uint64_t v = g_efer;

			LM_R(0) = (LM_R(0) & ~0xFFFFFFFFull) | (v & 0xFFFFFFFFull);
			LM_R(R_DX) = (LM_R(R_DX) & ~0xFFFFFFFFull) | (v >> 32);
		}
	} else if (!write) {
		LM_R(0) = LM_R(0) & ~0xFFFFFFFFull;
		LM_R(R_DX) = LM_R(R_DX) & ~0xFFFFFFFFull;
	}
	advance(2);
	return write ? STEP_CONTINUE : STEP_CONTINUE;
}

/*
 * `lgdt`/`lidt` with a ModRM operand: `0F 01 /2` and `/3`.
 *
 * The descriptor is 10 bytes in long mode (2-byte limit, 8-byte base), and the
 * operand is either memory or RIP-relative, which is how the compiler emits it.
 */
static enum step_result lm_descr(uint64_t pc, const struct lm_rex *rex, int is_idt)
{
	int reg, is_reg, len;
	uint64_t addr, base;
	uint16_t limit;

	if (lm_modrm(pc + 2, rex, &reg, &is_reg, &addr, &len, 0) < 0)
		return STEP_INVALID;
	if (is_reg)
		return STEP_INVALID;
	limit = (uint16_t)lm_rd(addr, 2);
	base = lm_rd(addr + 2, 8);
	if (is_idt) {
		g_idt_limit = limit;
		g_idt_base = base;
		g_idt_valid = 1;
	} else {
		g_gdt_limit = limit;
		g_gdt_base = base;
		g_gdt_valid = 1;
	}
	advance(2 + len);
	return STEP_CONTINUE;
}

/*
 * `0F EA` far jump: ptr16:64 (or ptr16:32 with a 66 prefix).
 *
 * This is the instruction that actually enters 64-bit mode in every OVMF-adjacent
 * payload: the selector points at a code descriptor with L=1, and the segment is
 * flat, so the landing address is exactly the offset.
 */
static enum step_result lm_far_jmp(uint64_t pc)
{
	uint32_t off;
	uint16_t sel;

	if (lm_opsize16) {
		off = (uint32_t)lm_rd(pc + 2, 4);
		sel = (uint16_t)lm_rd(pc + 6, 2);
		advance(8);
	} else {
		off = (uint32_t)lm_rd(pc + 2, 4);
		sel = (uint16_t)lm_rd(pc + 6, 2);
		advance(8);
	}
	g_sregs.cs.selector = sel;
	g_sregs.cs.base = 0;
	g_sregs.cs.limit = 0xFFFFFFFFu;
	g_sregs.cs.db = 0;
	g_sregs.cs.l = 1;
	cpu.lm = 1;
	cpu.db = 0;
	lm_opsize16 = 0;
	set_eip_linear(off);
	return STEP_CONTINUE;
}

/* ============================================================ the decoder */

/*
 * Resolve a Jcc condition code to a verdict.
 *
 * `cond` is the low four bits of the opcode: bit 0 is the sense, bits 1-3 pick
 * the condition. Bit 5 (parity) is never set, because no arithmetic in this
 * interpreter computes PF.
 */
static int lm_jcc_taken(int cond)
{
	int taken;

	switch (cond >> 1) {
	case 0: taken = cpu.of; break;
	case 1: taken = cpu.cf; break;
	case 2: taken = cpu.zf; break;
	case 3: taken = cpu.cf || cpu.zf; break;
	case 4: taken = cpu.sf; break;
	case 5: taken = 0; break;                    /* parity: not modelled */
	case 6: taken = (cpu.sf != cpu.of); break;
	case 7: taken = cpu.zf || (cpu.sf != cpu.of); break;
	default: taken = 0; break;
	}
	return (cond & 1) ? !taken : taken;
}

static enum step_result lm_step(void)
{
	struct lm_rex rex = {0, 0, 0, 0};
	uint64_t pc;
	uint8_t op;
	int n;

	/*
	 * Clear the REP flag before the prefix loop that sets it, not after:
	 * clearing it once the loop has run wipes the very thing being
	 * recorded, and the string moves then behave as if unprefixed.
	 */
	g_lm_rep = 0;
	g_lm_rep_len = 0;

	/* Prefixes, then REX. Both can repeat and the last one wins, which is
	 * how compilers emit `66 48 8b ...` and how they pad out of a loop. */
	for (;;) {
		uint8_t b = host_byte(lin_at());

		if (b == 0x66) { lm_opsize16 = 1; advance(1); continue; }
		if (b == 0x67) { advance(1); continue; }  /* addr-size: not used */
		/*
		 * F2/F3 -- REPNE/REPE. Record it: the only instruction here
		 * that distinguishes the two is the string family, where a
		 * plain `outsb` inside a `loop` must leave RCX alone while a
		 * `rep outsb` must consume it.
		 */
		if (b == 0xF2 || b == 0xF3) {
			g_lm_rep = 1;
			g_lm_rep_len += 1;
			advance(1);
			continue;
		}
		if (b == 0x2E || b == 0x36 || b == 0x3E || b == 0x26 ||
		    b == 0x64 || b == 0x65) { advance(1); continue; }
		if (b == 0xF0) { advance(1); continue; }
		break;
	}
	{
		uint8_t b = host_byte(lin_at());

		if (b >= 0x40 && b <= 0x4F) {
			rex.w = (b >> 3) & 1;
			rex.r = (b >> 2) & 1;
			rex.x = (b >> 1) & 1;
			rex.b = b & 1;
			advance(1);
		}
	}
	g_lm_rex = rex;
	pc = lin_at();
	op = host_byte(pc);
	n = lm_size(&rex);
	/*
	 * Instruction trace. Two levels, because they answer different
	 * questions: LMTRACE prints where the firmware is, and LMTRACE=2 adds
	 * the register state that says why. A stop that reports its address
	 * but not the values in flight costs an hour of guessing.
	 */
	if (g_lm_trace < 0) {
		const char *t = getenv("LMTRACE");

		g_lm_trace = (t != NULL) ? atoi(t) : 0;
	}
	if (g_lm_trace)
		fprintf(stderr, "TRACE pc=%llx op=%02x n=%d rsp=%llx rbp=%llx "
			"rbx=%llx rcx=%llx rdx=%llx w=%d\n",
			(unsigned long long)pc, op, n,
			(unsigned long long)LM_R(R_SP),
			(unsigned long long)LM_R(R_BP),
			(unsigned long long)LM_R(3),
			(unsigned long long)LM_R(1),
			(unsigned long long)LM_R(2), rex.w);

	switch (op) {
	case 0x90: case 0xFC: case 0xFD: case 0xF8:
		advance(1);
		lm_opsize16 = 0;
		return STEP_CONTINUE;

	case 0xFA:                      /* cli */
		cpu.iflag = 0;
		advance(1);
		lm_opsize16 = 0;
		return STEP_CONTINUE;

	case 0xFB:                      /* sti */
		cpu.iflag = 1;
		advance(1);
		lm_opsize16 = 0;
		return STEP_CONTINUE;

	/*
	 * 9C/9D -- pushfq and popfq.
	 *
	 * The flag word has to be assembled from the individual booleans this
	 * shim tracks rather than from a saved value: CF/ZF/SF/OF/IF live in
	 * separate fields and nothing else in long mode ever needs them
	 * packed, so until now there was no packer and a pushfq had no
	 * correct answer to give.
	 *
	 * Bit 1 is set because the architecture says it always reads as 1,
	 * and a firmware that checks for that is checking something real.
	 * PF is not modelled here and reads as 0; a caller that only wants
	 * to distinguish it from a saved flags word will not be fooled.
	 *
	 * OVMF's SevEsIsEnabled() is exactly `pushfq; pop rax; shr $9,ax;
	 * and $1,eax; ret` -- it reads IF to decide whether SEV-ES is
	 * active -- so this is on the path that mattered.
	 */
	case 0x9C: {                    /* pushfq */
		uint64_t f = 0x2;

		if (cpu.cf) f |= 0x001;
		if (cpu.zf) f |= 0x040;
		if (cpu.sf) f |= 0x080;
		if (cpu.of) f |= 0x800;
		if (cpu.iflag) f |= 0x200;
		LM_R_PRE(R_SP) -= 8;
		lm_wr(LM_R_PRE(R_SP), f, 8);
		advance(1);
		lm_opsize16 = 0;
		return STEP_CONTINUE;
	}

	case 0x9D: {                    /* popfq */
		uint64_t f = lm_rd(LM_R_PRE(R_SP), 8);

		LM_R_PRE(R_SP) += 8;
		cpu.cf = (int)(f & 0x001);
		cpu.zf = (int)((f >> 6) & 1);
		cpu.sf = (int)((f >> 7) & 1);
		cpu.of = (int)((f >> 11) & 1);
		cpu.iflag = (int)((f >> 9) & 1);
		advance(1);
		lm_opsize16 = 0;
		return STEP_CONTINUE;
	}

	/*
	 * CF -- iretq.
	 *
	 * The return from an interrupt: pop RIP, CS and RFLAGS, and if the
	 * privilege level changes, RSP and SS as well. Everything here runs at
	 * ring 0, so the four-register form is the only one that occurs, but
	 * the frame is the real one -- an interrupt delivered by this shim
	 * pushes exactly what this pops, and iret is the reason interrupt
	 * delivery is worth having at all: without it a handler has no way
	 * back to what it interrupted.
	 */
	case 0xCF: {
		uint64_t rsp = LM_R(R_SP);

		LM_R(0) = lm_rd(rsp + 0, 8);
		{
			uint16_t cs = (uint16_t)lm_rd(rsp + 8, 8);
			uint64_t flags = lm_rd(rsp + 16, 8);

			g_sregs.cs.selector = cs;
			cpu.iflag = (int)((flags >> 9) & 1);
		}
		rsp += 24;
		{
			/*
			 * A frame that also carries RSP/SS is one that crossed
			 * a privilege boundary. Nothing here runs below ring 0,
			 * but if the saved CS says ring 3 the extra pair is on
			 * the stack and reading it as if it were not would
			 * corrupt the stack silently.
			 */
			uint16_t cs = (uint16_t)lm_rd(LM_R(R_SP) + 8, 8);

			if ((cs & 3) != 0) {
				rsp = lm_rd(rsp, 8);
				rsp += 16;
			}
		}
		set_eip_linear(LM_R(0));
		LM_R(R_SP) = rsp;
		lm_opsize16 = 0;
		return STEP_CONTINUE;
	}

	/*
	 * C9 -- leave. `mov rbp, rsp; pop rbp`, the half of the frame
	 * teardown that the epilogue's `pop`s cannot express. Compiled C
	 * emits it for every function with a frame pointer, so leaving it
	 * out stops the firmware at the first return.
	 */
	case 0xC9:
		LM_R(R_SP) = LM_R(R_BP);
		LM_R(R_BP) = lm_rd(LM_R(R_SP), 8);
		LM_R(R_SP) += 8;
		advance(1);
		lm_opsize16 = 0;
		return STEP_CONTINUE;

	case 0xF4:
		advance(1);
		lm_opsize16 = 0;
		return STEP_HLT;

	case 0xCC: case 0xF1:      /* int3 / int1 */
		advance(1);
		lm_opsize16 = 0;
		raise_fault(3, 0);
		return STEP_FAULT;

	case 0x0F: {                    /* two-byte opcodes */
		uint8_t op2 = host_byte(pc + 1);

		switch (op2) {
		case 0x0B:              /* ud2 -> #UD(6) */
			advance(2);
			raise_fault(6, 0);
			return STEP_FAULT;
		case 0xA2:              /* cpuid */
			cpuid_execute();
			LM_R(0) = cpu.gpr[0];
			LM_R(1) = cpu.gpr[1];
			LM_R(3) = cpu.gpr[3];
			advance(2);
			return STEP_CONTINUE;
		case 0x31:              /* rdtsc */
			cpu.gpr[0] = (uint32_t)++g_tsc;
			cpu.gpr[3] = 0;
			LM_R(0) = cpu.gpr[0];
			LM_R(3) = 0;
			advance(2);
			return STEP_CONTINUE;
		/*
		 * 0F 1E FA -- endbr64.
		 *
		 * A no-op on hardware that does not implement CET, and a no-op
		 * here: the instruction exists only to mark a legal indirect
		 * branch target. Compiled C emits it at every function entry when
		 * the build enables IBT, which OVMF's does, so refusing it stops
		 * the firmware at the first C function it calls. The F3 prefix
		 * that normally precedes it is already consumed above.
		 */
		/*
		 * 0F 80..8F -- Jcc rel32.
		 *
		 * The 8-bit form (70..7F) is enough for hand-written assembly and
		 * was all this decoder had, but compiled C branches far more than
		 * 127 bytes, so every `if` in the DXE core needs this. It must be
		 * a case here rather than an `if` in the middle of the switch:
		 * an if-statement at that position falls through into whatever
		 * case follows, which silently executed endbr64's handler for
		 * every conditional branch.
		 */
		/*
		 * 0F 90..9F -- setcc r/m8.
		 *
		 * Materialises a condition code as a byte. Compiled C uses the
		 * pair `test; setcc; movzx` instead of a branch wherever the
		 * result is a bool.
		 */
		case 0x90: case 0x91: case 0x92: case 0x93:
		case 0x94: case 0x95: case 0x96: case 0x97:
		case 0x98: case 0x99: case 0x9A: case 0x9B:
		case 0x9C: case 0x9D: case 0x9E: case 0x9F: {
			int reg, is_reg, len;
			uint64_t addr;
			uint8_t m = host_byte(pc + 2);
			uint8_t val = lm_jcc_taken(op2 - 0x90) ? 1 : 0;

			if (lm_modrm(pc + 2, &rex, &reg, &is_reg, &addr, &len, 0) < 0)
				return STEP_INVALID;
			lm_store(is_reg, (m & 7) | (rex.b << 3), addr, 1, val);
			advance(2 + len);
			lm_opsize16 = 0;
			return STEP_CONTINUE;
		}

		/*
		 * 0F 40..4F -- cmovcc r, r/m.
		 *
		 * A conditional move. Compiled C uses it for `x = cond ? a : b`
		 * wherever the branch would be unpredictable, and OVMF's clib
		 * uses it in its integer formatting.
		 */
		case 0x40: case 0x41: case 0x42: case 0x43:
		case 0x44: case 0x45: case 0x46: case 0x47:
		case 0x48: case 0x49: case 0x4A: case 0x4B:
		case 0x4C: case 0x4D: case 0x4E: case 0x4F: {
			int reg, is_reg, len;
			uint64_t addr, v;

			if (lm_modrm(pc + 2, &rex, &reg, &is_reg, &addr, &len, 0) < 0)
				return STEP_INVALID;
			v = lm_load(is_reg, (host_byte(pc + 2) & 7) | (rex.b << 3),
				    addr, n);
			if (lm_jcc_taken(op2 - 0x40))
				lm_store(1, reg, 0, n, v);
			advance(2 + len);
			lm_opsize16 = 0;
			return STEP_CONTINUE;
		}

		case 0x80: case 0x81: case 0x82: case 0x83:
		case 0x84: case 0x85: case 0x86: case 0x87:
		case 0x88: case 0x89: case 0x8A: case 0x8B:
		case 0x8C: case 0x8D: case 0x8E: case 0x8F: {
			int32_t rel = (int32_t)(uint32_t)lm_rd(pc + 2, 4);

			if (lm_jcc_taken(op2 - 0x80))
				set_eip_linear(pc + 6 + (int64_t)rel);
			else
				advance(6);
			return STEP_CONTINUE;
		}

		case 0x1E:
			if (host_byte(pc + 2) == 0xFA) {
				advance(3);
				return STEP_CONTINUE;
			}
			return STEP_INVALID;

		case 0x1F:              /* multi-byte nop: takes a ModRM */
			{
				int reg, is_reg, len;
				uint64_t addr;

				if (lm_modrm(pc + 2, &rex, &reg, &is_reg, &addr,
					     &len, 0) < 0)
					return STEP_INVALID;
				advance(2 + len);
				return STEP_CONTINUE;
			}
		case 0xB6: case 0xB7: case 0xBE: case 0xBF: {
			int src_bytes = (op2 == 0xB6 || op2 == 0xBE) ? 1 : 2;
			int sign = (op2 == 0xBE || op2 == 0xBF);
			int reg, is_reg, len;
			uint64_t addr, v;

			if (lm_modrm(pc + 2, &rex, &reg, &is_reg, &addr, &len, 0) < 0)
				return STEP_INVALID;
			v = lm_load(is_reg, (host_byte(pc + 2) & 7) | (rex.b << 3),
				    addr, src_bytes);
			if (sign && src_bytes == 1)
				v = (uint64_t)(int64_t)(int8_t)v;
			else if (sign)
				v = (uint64_t)(int64_t)(int16_t)v;
			lm_store(1, reg, 0, n, v);
			advance(2 + len);
			lm_opsize16 = 0;
			return STEP_CONTINUE;
		}
		/*
		 * 0F BA /4..7 -- bt/bts/btr/btc r/m, imm8.
		 *
		 * /4 is the read-only bt, which is what firmware uses for
		 * feature probes; /5../7 write the bit back as well.
		 */
		case 0xBA: {
			uint8_t m = host_byte(pc + 2);
			int ext = (m >> 3) & 7;
			int reg, is_reg, len;
			uint64_t addr, v;
			unsigned bit;

			if (ext < 4 || (m & 0xC0) != 0xC0)
				return STEP_INVALID;
			if (lm_modrm(pc + 2, &rex, &reg, &is_reg, &addr, &len, 1) < 0)
				return STEP_INVALID;
			v = lm_load(is_reg, (m & 7) | (rex.b << 3), addr, n);
			bit = host_byte(pc + 2 + (uint64_t)len) & 63;
			cpu.cf = (int)((v >> bit) & 1);
			if (ext == 5)
				v |= (uint64_t)1 << bit;
			else if (ext == 6)
				v &= ~((uint64_t)1 << bit);
			else if (ext == 7)
				v ^= (uint64_t)1 << bit;
			if (ext != 4)
				lm_store(is_reg, (m & 7) | (rex.b << 3), addr, n, v);
			advance(2 + len + 1);
			lm_opsize16 = 0;
			return STEP_CONTINUE;
		}
		case 0x05:              /* syscall: no kernel to enter */
			advance(2);
			return STEP_FAULT;
		case 0x20:              /* mov r64, crN */
			return lm_mov_cr(pc, &rex, 0);
		case 0x22:              /* mov crN, r64 */
			return lm_mov_cr(pc, &rex, 1);
		case 0x30:              /* wrmsr */
			return lm_msr(1);
		case 0x32:              /* rdmsr */
			return lm_msr(0);
		case 0x01: {            /* group 7, plus the VMX/SVM block */
			uint8_t m7 = host_byte(pc + 2);
			int ext = (m7 >> 3) & 7;

			/*
			 * The hypervisor-probe family is identified by the *whole*
			 * ModRM byte, not by the /reg field: `0f 01 d9` is vmcall,
			 * and 0xd9 also happens to be /3, which is lidt. Matching
			 * on ext == 3 here would turn every lidt into a vmcall.
			 * Firmware probes for a hypervisor by executing one of
			 * these and catching the #UD that real hardware raises.
			 * This machine has no hypervisor, so the honest answer is
			 * the same #UD -- announcing one would send OVMF down a
			 * paravirtual path that does not exist here.
			 */
			/*
			 * 0F 01 D9 -- vmcall.
			 *
			 * Real hardware raises #UD here, and firmware probes for
			 * a hypervisor by catching it. But OVMF probes *before*
			 * it has installed an IDT: its CPU_THEN_64BIT trampoline
			 * deliberately loads a null IDT (see the all-zero
			 * pseudo-descriptor at 0xfffffd60) and the real handler
			 * table does not exist until DXE builds one. Raising #UD
			 * there is a triple fault, not a probe.
			 *
			 * So the instruction is a no-op, which is exactly what a
			 * machine with no hypervisor and no IDT can honestly do.
			 * The guest's probe then concludes "no hypervisor",
			 * which is the truth.
			 */
			if (m7 == 0xD9) {
				advance(3);
				return STEP_CONTINUE;
			}
			if (ext == 2)    /* lgdt */
				return lm_descr(pc, &rex, 0);
			if (ext == 3)    /* lidt */
				return lm_descr(pc, &rex, 1);
			/* /0 (sgdt) and /4 (smsw) are read by feature probes;
			 * neither result is used for anything modelled here. */
			if (ext == 0 || ext == 4) {
				advance(3);
				return STEP_CONTINUE;
			}
			return STEP_INVALID;
		}
		case 0xEA:              /* far jmp ptr16:32/64 */
			return lm_far_jmp(pc);
		default:
			return STEP_INVALID;
		}
	}

	/*
	 * The ALU block: 00-3F. op&7 is the operation, op&1 picks the operand
	 * size (even = byte), and op&2 says whether the register field is the
	 * destination.
	 */
	case 0x00: case 0x01: case 0x02: case 0x03:
	case 0x08: case 0x09: case 0x0A: case 0x0B:
	case 0x10: case 0x11: case 0x12: case 0x13:
	case 0x18: case 0x19: case 0x1A: case 0x1B:
	case 0x20: case 0x21: case 0x22: case 0x23:
	case 0x28: case 0x29: case 0x2A: case 0x2B:
	case 0x30: case 0x31: case 0x32: case 0x33:
	case 0x38: case 0x39: case 0x3A: case 0x3B: {
		int bytes = (op & 1) ? n : 1;
		int reg_is_dst = (op & 2) /* 02/03: dst is the reg field */;
		/*
		 * The operation is selected by bits 3-5, not bits 0-2: 0x20 is
		 * `and`, 0x21 is `and r/m32, r32`. Reading the low three bits
		 * instead makes 0x21 look like `or`, and `and %rax,%rsi` with
		 * RAX = 0xffffffff then leaves RSI at 0xffffffff instead of
		 * clearing it. OVMF masks a jump target with exactly that pair
		 * immediately before `jmp *%rsi`, so the firmware jumped to
		 * 0xffffffff and ran off into unmapped memory.
		 */
		int sub = (op >> 3) & 7;
		int reg, is_reg, len;
		uint64_t addr, a, b, r;
		uint64_t m = lm_mask(bytes);

		if (lm_modrm(pc + 1, &rex, &reg, &is_reg, &addr, &len, 0) < 0)
			return STEP_INVALID;
		if (reg_is_dst) {
			a = (bytes == 1) ? lm_byte_get(&rex, reg)
					 : (LM_R(reg) & m);     /* dst reg */
			b = lm_load(is_reg, (host_byte(pc + 1) & 7) | (rex.b << 3),
				    addr, bytes);
		} else {
			a = lm_load(is_reg, (host_byte(pc + 1) & 7) | (rex.b << 3),
				    addr, bytes);
			b = (bytes == 1) ? lm_byte_get(&rex, reg)
					 : (LM_R(reg) & m);     /* src reg */
		}
		switch (sub) {
		case 0: r = (a + b) & m; lm_flags_add(a, b, r); break;
		case 1: r = (a | b) & m; lm_flags_logic(r); break;
		case 2: r = (a + b + (uint64_t)cpu.cf) & m; break;         /* adc */
		case 3: r = (a - b - (uint64_t)cpu.cf) & m;
			lm_flags_sub(a, (b + (uint64_t)cpu.cf) & m); break;/* sbb */
		case 4: r = (a & b) & m; lm_flags_logic(r); break;
		case 5: r = (a - b) & m; lm_flags_sub(a, b); break;
		case 6: r = (a ^ b) & m; lm_flags_logic(r); break;
		default: (void)lm_flags_sub(a, b); r = 0; break;           /* cmp */
		}
		if (sub != 7) {
			if (reg_is_dst) {
				/* A byte write to a high-byte register must
				 * not clear the other seven bytes of the
				 * 64-bit register, so it needs the
				 * read-modify-write path. */
				if (bytes == 1)
					lm_byte_set(&rex, reg, (uint8_t)r);
				else
					lm_store(1, reg, 0, bytes, r);
			} else
				lm_store(is_reg, (host_byte(pc + 1) & 7) | (rex.b << 3),
					 addr, bytes, r);
		}
		advance(1 + len);
		lm_opsize16 = 0;
		return STEP_CONTINUE;
	}

	/*
	 * 6C..6F -- string I/O: insb/insw/outsb/outsw.
	 *
	 * OVMF's DebugLib falls back to writing its message one byte at a time
	 * with `outsb` when it decides the port is a plain `out 0xE9` style
	 * console. The whole loop is `lodsb; out dx, al; loop`, so this has to
	 * move RSI/RDI as well as perform the port access -- advancing only
	 * the port would re-send the same byte forever.
	 *
	 * In long mode the source/destination index is the 64-bit register,
	 * and the address-size prefix (0x67) is what selects ESI/EDI. That
	 * prefix is consumed above without being recorded, so this uses the
	 * 64-bit form, which is the one the firmware emits.
	 */
	case 0x6C: case 0x6D: case 0x6E: case 0x6F: {
		int bytes = (op & 1) ? 2 : 1;
		int is_out = (op >= 0x6E);
		int step = (bytes == 2) ? 2 : 1;
		uint16_t port = (uint16_t)(LM_R(2) & 0xFFFF);
		int count = 0;

		/*
		 * With a REP prefix this repeats ECX times. The prefix is
		 * consumed above and not recorded, so the loop runs while ECX
		 * is non-zero: a bare instruction has whatever ECX the caller
		 * left, which for a non-REP use is not the count. Guard with
		 * both ECX and a hard bound so a wrapped count cannot hang the
		 * run.
		 */
		/*
		 * A REP prefix consumes RCX; a bare instruction does not touch
		 * it. The firmware writes characters with `outsb` inside a
		 * `loop`, so decrementing RCX here without a REP present
		 * halved the count and printed every other byte.
		 */
		count = g_lm_rep ? (int)(LM_R(R_CX) & 0xFFFFFFFFull) : 1;
		/*
		 * RCX is unsigned in the ISA, so a "negative" low half is a
		 * large count, not a reason to stop. Returning here without
		 * advancing EIP left the instruction to be re-executed
		 * forever on a count it would never reach.
		 */
		if (g_lm_rep && LM_R(R_CX) == 0) {
			advance(1 + g_lm_rep_len);
			return STEP_CONTINUE;
		}
		/*
		 * A REP count that does not fit a sane string is not a string;
		 * it is a length the caller computed wrong. Clamping the
		 * *count* alone is not enough, because the source index keeps
		 * walking and would read past the buffer into whatever
		 * follows. Stopping the repeat at the clamp is what keeps a
		 * bad length from turning into a read of unmapped memory.
		 */
		if (count > 0x10000) {
			LM_R(R_CX) = 0x10000;
			count = 0x10000;
		}
		(void)count;

		/*
		 * One byte per KVM_RUN exit, the way `out dx, al` already
		 * works: the source byte is loaded into AL and the exit is
		 * raised, so the port write goes to the VMM exactly as a
		 * single-byte `out` would. The index register and the repeat
		 * count are advanced *before* the exit so that resuming the
		 * instruction after the exit continues at the next byte
		 * instead of sending this one again.
		 */
		if (!is_out) {
			/*
			 * insb/insw need a port read, which this decoder has
			 * no path for that also writes memory. Nothing in this
			 * firmware path uses it; refusing is better than
			 * writing zeroes and calling it input.
			 */
			return STEP_INVALID;
		}
		{
			uint32_t v = (bytes == 2)
				? (uint32_t)lm_rd(LM_R(R_SI), 2)
				: (uint32_t)host_byte(LM_R(R_SI));

			LM_R(R_SI) += (uint64_t)step;
			/*
			 * REP repeats the instruction, so the guest must resume
			 * at the same EIP until the count runs out. Advancing
			 * unconditionally sent one byte and then jumped past
			 * the rest of the string -- which is why a debug
			 * message arrived as a single character.
			 */
			if (g_lm_rep)
				LM_R(R_CX) = LM_R(R_CX) - 1;
			LM_R(0) = (LM_R(0) & ~0xFFull) | (v & 0xFF);
			if (bytes == 2)
				LM_R(0) = (LM_R(0) & ~0xFFFFull) | (v & 0xFFFF);
			g_io_width = bytes;
			g_io_port = port;
			if (!g_lm_rep || LM_R(R_CX) == 0)
				advance(1);
			lm_io_is_64bit = 1;
			g_io_in_target = R_AX;
			return STEP_IO_OUT;
		}
	}

	/*
	 * 86/87 -- xchg r/m, r.
	 *
	 * Both operands are read and both are written, which is why this
	 * cannot ride on the mov handler. Compiled C uses it to swap two
	 * locals, and OVMF's DebugLib reaches it while picking its output
	 * device.
	 */
	case 0x86: case 0x87: {
		int bytes = (op == 0x86) ? 1 : n;
		int reg, is_reg, len;
		uint64_t addr, a, b;
		int rm = (host_byte(pc + 1) & 7) | (rex.b << 3);

		if (lm_modrm(pc + 1, &rex, &reg, &is_reg, &addr, &len, 0) < 0)
			return STEP_INVALID;
		a = lm_load(is_reg, rm, addr, bytes);
		b = lm_load(1, reg, 0, bytes);
		lm_store(is_reg, rm, addr, bytes, b);
		lm_store(1, reg, 0, bytes, a);
		advance(1 + len);
		lm_opsize16 = 0;
		return STEP_CONTINUE;
	}

	/* ---- mov ---- */
	case 0x88: case 0x89: case 0x8A: case 0x8B: {
		int bytes = (op & 1) ? n : 1;
		int reg, is_reg, len;
		uint64_t addr;

		if (lm_modrm(pc + 1, &rex, &reg, &is_reg, &addr, &len, 0) < 0)
			return STEP_INVALID;
		if (op & 2) {           /* 8A/8B: reg <- r/m */
			uint64_t v = lm_load(is_reg, (host_byte(pc + 1) & 7) |
						  (rex.b << 3), addr, bytes);

			lm_store(1, reg, 0, bytes, v);
		} else {                /* 88/89: r/m <- reg */
			uint64_t v = LM_R(reg) & lm_mask(bytes);

			lm_store(is_reg, (host_byte(pc + 1) & 7) | (rex.b << 3),
				 addr, bytes, v);
		}
		advance(1 + len);
		lm_opsize16 = 0;
		return STEP_CONTINUE;
	}

	case 0x8D: {                    /* lea r, m */
		int reg, is_reg, len;
		uint64_t addr;

		if (lm_modrm(pc + 1, &rex, &reg, &is_reg, &addr, &len, 0) < 0)
			return STEP_INVALID;
		if (is_reg)
			return STEP_INVALID;
		lm_store(1, reg, 0, n, addr);
		advance(1 + len);
		lm_opsize16 = 0;
		return STEP_CONTINUE;
	}

	case 0x8E:                      /* mov Sreg, r/m16 */
		return lm_mov_sreg(pc, &rex);

	case 0xB0: case 0xB1: case 0xB2: case 0xB3:
	case 0xB4: case 0xB5: case 0xB6: case 0xB7:
		lm_store(1, (op - 0xB0) | (rex.b << 3), 0, 1, host_byte(pc + 1));
		advance(2);
		lm_opsize16 = 0;
		return STEP_CONTINUE;

	case 0xB8: case 0xB9: case 0xBA: case 0xBB:
	case 0xBC: case 0xBD: case 0xBE: case 0xBF: {
		uint64_t v;

		if (n == 8) {
			v = lm_rd(pc + 1, 8);
			advance(9);
		} else if (n == 2) {
			v = lm_rd(pc + 1, 2);
			advance(3);
		} else {
			v = lm_rd(pc + 1, 4);
			advance(5);
		}
		lm_store(1, (op - 0xB8) | (rex.b << 3), 0, n, v);
		lm_opsize16 = 0;
		return STEP_CONTINUE;
	}

	/*
	 * C1 /4..7 -- shifts by a constant: shl, shr, sar, rol, ror.
	 *
	 * `c1 ea 20` (shr edx, 32) is how a 64-bit value in EDX:EAX is split
	 * before an MSR write, so OVMF uses it whenever it programs an MSR.
	 */
	case 0xC1: {
		int reg, is_reg, len, ext;
		uint64_t addr, v, cnt, m = lm_mask(n);

		if (lm_modrm(pc + 1, &rex, &reg, &is_reg, &addr, &len, 1) < 0)
			return STEP_INVALID;
		ext = reg;
		v = lm_load(is_reg, (host_byte(pc + 1) & 7) | (rex.b << 3),
			    addr, n) & m;
		cnt = host_byte(pc + 1 + (uint64_t)len) & (n == 8 ? 63 : 31);
		switch (ext) {
		case 4: v = (v << cnt) & m; break;                       /* shl */
		case 5: v = cnt ? (v >> cnt) : v; break;                 /* shr */
		case 7: {                                                /* sar */
			int64_t sv = (int64_t)(v << (64 - n * 8)) >>
				     (64 - n * 8);

			v = (cnt ? (uint64_t)(sv >> cnt) : (uint64_t)sv) & m;
			break;
		}
		case 0: if (cnt) { uint64_t w = n * 8;
			    v = ((v << cnt) | (v >> (w - cnt))) & m; } break;
		case 1: if (cnt) { uint64_t w = n * 8;
			    v = ((v >> cnt) | (v << (w - cnt))) & m; } break;
		default: return STEP_INVALID;
		}
		lm_store(is_reg, (host_byte(pc + 1) & 7) | (rex.b << 3),
			 addr, n, v);
		advance(1 + len + 1);
		return STEP_CONTINUE;
	}

	/*
	 * The accumulator-immediate forms: 04/05 add, 0C/0D or, 1C/1D sbb,
	 * 24/25 and, 2C/2D sub, 34/35 xor, 3C/3D cmp al/eax/rax, imm.
	 *
	 * Compiled C uses the 32-bit forms constantly for range checks
	 * (`cmp eax, limit`), and the 8-bit forms for masking a byte out of a
	 * word.
	 */
	case 0x04: case 0x05: case 0x0C: case 0x0D:
	case 0x24: case 0x25: case 0x2C: case 0x2D:
	case 0x34: case 0x35: case 0x3C: case 0x3D: {
		int byte = (op & 1) == 0;
		int sub = (op >> 3) & 7;
		uint64_t m = byte ? 0xFFull : lm_mask(n);
		uint64_t imm, a, r;

		if (byte) {
			imm = host_byte(pc + 1);
			advance(2);
		} else if (n == 8) {
			/* 64-bit operand size: imm32, sign-extended */
			imm = (uint64_t)(int64_t)(int32_t)(uint32_t)lm_rd(pc + 1, 4);
			advance(5);
		} else if (n == 2) {
			imm = lm_rd(pc + 1, 2);
			advance(3);
		} else {
			imm = lm_rd(pc + 1, 4);
			advance(5);
		}
		imm &= m;
		a = LM_R(0) & m;
		switch (sub) {
		case 0: case 2: case 3: case 4: case 5: case 6:
			break;
		}
		switch (sub) {
		case 0: r = (a + imm) & m; lm_flags_add(a, imm, r); break;
		case 1: r = (a | imm) & m; lm_flags_logic(r); break;
		case 2: r = (a + imm + (uint64_t)cpu.cf) & m; break;
		case 3: r = (a - imm - (uint64_t)cpu.cf) & m;
			lm_flags_sub(a, imm + (uint64_t)cpu.cf); break;
		case 4: r = (a & imm) & m; lm_flags_logic(r); break;
		case 5: r = (a - imm) & m; lm_flags_sub(a, imm); break;
		case 6: r = (a ^ imm) & m; lm_flags_logic(r); break;
		default: (void)lm_flags_sub(a, imm); r = 0; break;
		}
		if (sub != 7) {
			if (byte)
				LM_R(0) = (LM_R(0) & ~0xFFull) | (r & 0xFF);
			else if (n == 2)
				LM_R(0) = (LM_R(0) & ~0xFFFFull) | (r & 0xFFFF);
			else if (n == 8)
				LM_R(0) = r;
			else
				LM_R(0) = (r & 0xFFFFFFFFull);
		}
		lm_opsize16 = 0;
		return STEP_CONTINUE;
	}

	/*
	 * C6 /0 and C7 /0 -- mov r/m, imm.
	 *
	 * The most common instruction in compiled C. C7 always takes an imm32
	 * (sign-extended for a 64-bit operand), never an imm64: same rule as
	 * group 1's 0x81, and the same trap.
	 */
	case 0xC6: case 0xC7: {
		int bytes = (op == 0xC6) ? 1 : n;
		/*
		 * The immediate's width follows the operand size, not opcode
		 * table habit. `C7 /0` takes an imm16 under a 66 prefix and
		 * an imm32 otherwise, and never an imm64 even with REX.W --
		 * there REX.W only sign-extends the imm32.
		 *
		 * Hardcoding imm32 here made `66 c7 85 disp32 imm16` consume
		 * ten bytes instead of eight: the guest then executed the
		 * last two bytes of its own immediate as an instruction and
		 * everything after them was decoded at the wrong offset, so
		 * a perfectly good `call` two bytes later never ran.
		 */
		int iplen = (op == 0xC6) ? 1 : (lm_opsize16 ? 2 : 4);
		int reg, is_reg, len;
		uint64_t addr, imm, v;
		uint8_t rmext;

		if (lm_modrm(pc + 1, &rex, &reg, &is_reg, &addr, &len, iplen) < 0)
			return STEP_INVALID;
		if (reg != 0)                   /* /0 is the only defined form */
			return STEP_INVALID;
		rmext = (host_byte(pc + 1) & 7) | (rex.b << 3);
		if (op == 0xC6) {
			imm = host_byte(pc + 1 + (uint64_t)len);
		} else {
			if (iplen == 2)
				imm = lm_rd(pc + 1 + (uint64_t)len, 2);
			else
				imm = (uint64_t)(int64_t)(int32_t)(uint32_t)
					lm_rd(pc + 1 + (uint64_t)len, 4);
			if (bytes == 2)
				imm &= 0xFFFF;
		}
		v = imm & lm_mask(bytes);
		lm_store(is_reg, rmext, addr, bytes, v);
		advance(1 + len + iplen);
		lm_opsize16 = 0;
		return STEP_CONTINUE;
	}

	case 0x80: case 0x81: case 0x83: {   /* group 1, immediate */
		int bytes = (op == 0x80) ? 1 : n;
		int reg, is_reg, len, ext, iplen;
		uint64_t addr, imm, a, r;
		uint64_t ip;
		uint64_t m = lm_mask(bytes);

		/*
		 * The immediate's width has to be known *before* the ModRM is
		 * decoded, because a RIP-relative operand is measured from the
		 * end of the whole instruction, immediate included.
		 *
		 * 0x80 takes imm8, 0x83 takes a sign-extended imm8, and 0x81
		 * takes imm32 *even when the operation is 64-bit* -- that is the
		 * one place in the encoding where the immediate does not follow
		 * the operand size. Reading 8 bytes here subtracts a garbage
		 * 64-bit quantity: `48 81 ec 00 10 00 00` (sub rsp, 0x1000)
		 * became "subtract 0x00000000_00001000 plus whatever followed",
		 * which corrupts RSP while still leaving `0x81ef98` in its low
		 * half. The stack then points somewhere unmapped and the failure
		 * surfaces much later as a write to a bogus address.
		 */
		/*
		 * 0x80 takes an imm8, 0x83 a sign-extended imm8, and 0x81 an
		 * immediate the width of the operand -- imm32 normally, but
		 * imm16 under a 66 prefix. That prefix is the difference
		 * between `66 81 fb 57 0d` (cmp $0xd57,%bx, five bytes) and
		 * a nine-byte read that swallows the following `je` and
		 * dispatches through its displacement bytes.
		 */
		iplen = (op == 0x83) ? 1
			: (op == 0x81) ? (lm_opsize16 ? 2 : 4) : bytes;
		if (lm_modrm(pc + 1, &rex, &reg, &is_reg, &addr, &len, iplen) < 0)
			return STEP_INVALID;
		ext = reg;
		ip = pc + 1 + (uint64_t)len;
		/*
		 * The read must use the same width iplen just told the ModRM
		 * decoder, or the decode and the load disagree: an 8-byte read
		 * here after a 4-byte iplen pulls in the next instruction's
		 * bytes as the immediate's high half.
		 */
		if (op == 0x83) {
			imm = (uint64_t)(int64_t)(int8_t)host_byte(ip);
		} else if (iplen == 1) {
			imm = host_byte(ip);
		} else if (iplen == 2) {
			imm = lm_rd(ip, 2);
		} else {
			/* imm32, sign-extended to the operand size */
			imm = (uint64_t)(int64_t)(int32_t)(uint32_t)lm_rd(ip, 4);
		}
		a = lm_load(is_reg, (host_byte(pc + 1) & 7) | (rex.b << 3), addr, bytes);
		switch (ext) {
		case 0: r = (a + imm) & m; lm_flags_add(a, imm & m, r); break;
		case 1: r = (a | imm) & m; lm_flags_logic(r); break;
		case 2: r = (a + imm + (uint64_t)cpu.cf) & m; break;
		case 3: r = (a - imm - (uint64_t)cpu.cf) & m;
			lm_flags_sub(a, imm & m); break;
		case 4: r = (a & imm) & m; lm_flags_logic(r); break;
		case 5: r = (a - imm) & m; lm_flags_sub(a, imm & m); break;
		case 6: r = (a ^ imm) & m; lm_flags_logic(r); break;
		default: (void)lm_flags_sub(a, imm & m); r = 0; break;
		}
		if (ext != 7)
			lm_store(is_reg, (host_byte(pc + 1) & 7) | (rex.b << 3),
				 addr, bytes, r);
		advance(1 + len + iplen);
		lm_opsize16 = 0;
		return STEP_CONTINUE;
	}

	/*
	 * F6 /0..7 and F7 /0..7 -- the unary group: test, not, neg, mul,
	 * imul, div, idiv.
	 *
	 * /0 (test r/m, imm) is by far the most common, but a firmware that
	 * does any division at all needs /4../7 for it to make progress, and
	 * a 64-bit divide producing a zero quotient silently is worse than
	 * stopping.
	 */
	case 0xF6: case 0xF7: {
		int bytes = (op == 0xF6) ? 1 : n;
		int iplen = (op == 0xF6) ? 1 : 4;
		uint64_t m = lm_mask(bytes);
		int reg, is_reg, len, ext;
		uint64_t addr, a, r;
		uint8_t rmext = (host_byte(pc + 1) & 7) | (rex.b << 3);

		if (lm_modrm(pc + 1, &rex, &reg, &is_reg, &addr, &len,
			     (n == 8 ? 0 : 0)) < 0)
			return STEP_INVALID;
		ext = reg;
		if (ext == 0) {                 /* test r/m, imm */
			uint64_t imm = (op == 0xF6)
				? host_byte(pc + 1 + (uint64_t)len)
				: (uint64_t)(int64_t)(int32_t)(uint32_t)
				  lm_rd(pc + 1 + (uint64_t)len, 4);

			a = lm_load(is_reg, rmext, addr, bytes) & m;
			lm_flags_logic(a & imm & m);
			advance(1 + len + iplen);
			lm_opsize16 = 0;
			return STEP_CONTINUE;
		}
		a = lm_load(is_reg, rmext, addr, bytes) & m;
		if (ext == 2) {                 /* not */
			lm_store(is_reg, rmext, addr, bytes, ~a & m);
			advance(1 + len);
			lm_opsize16 = 0;
			return STEP_CONTINUE;
		}
		if (ext == 3) {                 /* neg */
			r = (0 - a) & m;
			lm_flags_sub(0, a);
			lm_store(is_reg, rmext, addr, bytes, r);
			advance(1 + len);
			lm_opsize16 = 0;
			return STEP_CONTINUE;
		}
		/*
		 * mul/imul: RAX * operand -> RDX:RAX (unsigned / signed).
		 * div/idiv: RDX:RAX / operand -> quotient in RAX, remainder in
		 * RDX. A division by zero raises #DE(0) rather than producing a
		 * silently wrong answer.
		 */
		if (ext == 4 || ext == 5) {
			uint64_t hi, lo;

			if (bytes == 8) {
				unsigned __int128 p = (unsigned __int128)LM_R(0) * a;

				lo = (uint64_t)p;
				hi = (uint64_t)(p >> 64);
				if (ext == 5) {
					__int128 sp = (__int128)(int64_t)LM_R(0) *
						      (int64_t)a;

					lo = (uint64_t)sp;
					hi = (uint64_t)(sp >> 64);
				}
			} else {
				uint64_t p = (LM_R(0) & 0xFFFFFFFFull) * a;

				lo = p & 0xFFFFFFFFull;
				hi = (p >> 32) & 0xFFFFFFFFull;
				if (ext == 5) {
					int64_t sp = (int64_t)(int32_t)LM_R(0) *
						     (int64_t)(int32_t)a;

					lo = (uint64_t)sp & 0xFFFFFFFFull;
					hi = ((uint64_t)sp >> 32) & 0xFFFFFFFFull;
				}
			}
			if (bytes == 8) {
				LM_R(0) = lo;
				LM_R(2) = hi;
			} else {
				LM_R(0) = (LM_R(0) & ~0xFFFFFFFFull) |
					  (lo & 0xFFFFFFFFull);
				LM_R(2) = (LM_R(2) & ~0xFFFFFFFFull) |
					  (hi & 0xFFFFFFFFull);
			}
			cpu.cf = hi != 0;
			cpu.of = hi != 0;
			advance(1 + len);
			lm_opsize16 = 0;
			return STEP_CONTINUE;
		}
		if (ext == 6 || ext == 7) {
			if (a == 0) {
				advance(1 + len);
				raise_fault(0, 0);      /* #DE */
				return STEP_FAULT;
			}
			if (bytes == 8) {
				unsigned __int128 n = ((unsigned __int128)LM_R(2) << 64) |
						      LM_R(0);
				uint64_t q, rem;

				if (ext == 6) {
					q = (uint64_t)(n / a);
					rem = (uint64_t)(n % a);
				} else {
					__int128 sn = (__int128)(n);
					int64_t sa = (int64_t)a;

					q = (uint64_t)(sn / sa);
					rem = (uint64_t)(sn % sa);
				}
				LM_R(0) = q;
				LM_R(2) = rem;
			} else {
				uint64_t n = ((LM_R(2) & 0xFFFFFFFFull) << 32) |
					     (LM_R(0) & 0xFFFFFFFFull);
				uint64_t q, rem;

				if (ext == 6) {
					q = n / a;
					rem = n % a;
				} else {
					int64_t sn = (int64_t)(int32_t)n;
					int64_t sa = (int64_t)(int32_t)a;

					q = (uint64_t)sn / (uint64_t)sa;
					rem = (uint64_t)sn % (uint64_t)sa;
				}
				LM_R(0) = (LM_R(0) & ~0xFFFFFFFFull) |
					  (q & 0xFFFFFFFFull);
				LM_R(2) = (LM_R(2) & ~0xFFFFFFFFull) |
					  (rem & 0xFFFFFFFFull);
			}
			advance(1 + len);
			lm_opsize16 = 0;
			return STEP_CONTINUE;
		}
		return STEP_INVALID;
	}

	/*
	 * 63 /r -- movsxd r64, r/m32.
	 *
	 * Sign-extend a 32-bit value into a 64-bit register. Every `int`
	 * promoted to `INTN` or a pointer goes through this, so it is among
	 * the most frequent instructions in 64-bit C. The operand size is
	 * fixed at 32 bits by the encoding: a 66 prefix is ignored, and REX.W
	 * is implied.
	 */
	case 0x63: {
		int reg, is_reg, len;
		uint64_t addr, v;

		if (lm_modrm(pc + 1, &rex, &reg, &is_reg, &addr, &len, 0) < 0)
			return STEP_INVALID;
		v = lm_load(is_reg, (host_byte(pc + 1) & 7) | (rex.b << 3), addr, 4);
		lm_store(1, reg, 0, n == 8 ? 8 : n,
			 (uint64_t)(int64_t)(int32_t)(uint32_t)v);
		advance(1 + len);
		lm_opsize16 = 0;
		return STEP_CONTINUE;
	}

	/*
	 * 98 -- cwde / cdqe (and cbw with a 66 prefix).
	 *
	 * Sign-extend the accumulator into the next wider register. Appears
	 * wherever compiled C widens an int to a pointer-sized value, which
	 * after a `movsx` or an `int`-returning call is very often.
	 */
	case 0x98:
		if (lm_opsize16)
			LM_R(0) = (LM_R(0) & ~0xFFFFull) |
				  (uint64_t)(uint16_t)(int8_t)(LM_R(0) & 0xFF);
		else if (n == 2)
			LM_R(0) = (LM_R(0) & ~0xFFFFull) |
				  (uint64_t)(uint16_t)(int16_t)(LM_R(0) & 0xFFFF);
		else if (n == 8)
			LM_R(0) = (uint64_t)(int64_t)(int32_t)(LM_R(0) & 0xFFFFFFFFull);
		else
			LM_R(0) = (LM_R(0) & ~0xFFFFFFFFull) |
				  (uint64_t)(uint32_t)(int16_t)(LM_R(0) & 0xFFFF);
		lm_opsize16 = 0;
		advance(1);
		return STEP_CONTINUE;

	/*
	 * 99 -- cdq / cqo. Sign-extend the accumulator into RDX:DX, which is
	 * how a signed division is set up.
	 */
	case 0x99:
		if (n == 8)
			LM_R(2) = (LM_R(0) & (1ull << 63)) ? ~0ull : 0ull;
		else if (n == 2)
			LM_R(2) = (LM_R(2) & ~0xFFFFull) |
				  ((LM_R(0) & 0x8000ull) ? 0xFFFFull : 0ull);
		else
			LM_R(2) = (LM_R(2) & ~0xFFFFFFFFull) |
				  ((LM_R(0) & 0x80000000ull)
				   ? 0xFFFFFFFFull : 0ull);
		lm_opsize16 = 0;
		advance(1);
		return STEP_CONTINUE;

	case 0x84: case 0x85: {          /* test r/m, r */
		int bytes = (op == 0x84) ? 1 : n;
		int reg, is_reg, len;
		uint64_t addr, v;

		if (lm_modrm(pc + 1, &rex, &reg, &is_reg, &addr, &len, 0) < 0)
			return STEP_INVALID;
		v = lm_load(is_reg, (host_byte(pc + 1) & 7) | (rex.b << 3), addr,
			    bytes) & (LM_R(reg) & lm_mask(bytes));
		lm_flags_logic(v);
		advance(1 + len);
		lm_opsize16 = 0;
		return STEP_CONTINUE;
	}

	case 0xA8: case 0xA9: {          /* test al/eax, imm */
		int bytes = (op == 0xA8) ? 1 : n;
		uint64_t imm = lm_rd(pc + 1, bytes);

		lm_flags_logic((LM_R(0) & lm_mask(bytes)) & imm);
		advance(1 + bytes);
		lm_opsize16 = 0;
		return STEP_CONTINUE;
	}

	/* ---- push/pop ---- */
	case 0x50: case 0x51: case 0x52: case 0x53:
	case 0x54: case 0x55: case 0x56: case 0x57:
		LM_R(R_SP) -= 8;
		lm_wr(LM_R(R_SP), LM_R((op - 0x50) | (rex.b << 3)), 8);
		advance(1);
		return STEP_CONTINUE;

	case 0x58: case 0x59: case 0x5A: case 0x5B:
	case 0x5C: case 0x5D: case 0x5E: case 0x5F:
		LM_R((op - 0x58) | (rex.b << 3)) = lm_rd(LM_R(R_SP), 8);
		LM_R(R_SP) += 8;
		advance(1);
		return STEP_CONTINUE;

	case 0x68:                      /* push imm32, sign-extended */
		LM_R(R_SP) -= 8;
		lm_wr(LM_R(R_SP), (uint64_t)(int64_t)(int32_t)(uint32_t)lm_rd(pc + 1, 4), 8);
		advance(5);
		return STEP_CONTINUE;

	case 0x6A:                      /* push imm8 */
		LM_R(R_SP) -= 8;
		lm_wr(LM_R(R_SP), (uint64_t)(int64_t)(int8_t)host_byte(pc + 1), 8);
		advance(2);
		return STEP_CONTINUE;

	case 0xC3:                      /* ret */
		{
			uint64_t t = lm_rd(LM_R(R_SP), 8);

			LM_R(R_SP) += 8;
			set_eip_linear(t);
			lm_opsize16 = 0;
			return STEP_CONTINUE;
		}

	case 0xE8:                      /* call rel32 (rel16 with 0x66) */
		{
			int32_t rel;
			uint64_t next;

			if (lm_opsize16) {
				rel = (int32_t)(int16_t)(uint16_t)lm_rd(pc + 1, 2);
				next = pc + 3;
			} else {
				rel = (int32_t)(uint32_t)lm_rd(pc + 1, 4);
				next = pc + 5;
			}
			lm_opsize16 = 0;

			LM_R(R_SP) -= 8;
			lm_wr(LM_R(R_SP), next, 8);
			set_eip_linear(next + (int64_t)rel);
			return STEP_CONTINUE;
		}

	case 0xE9:                      /* jmp rel32 (rel16 with 0x66) */
		if (lm_opsize16) {
			lm_opsize16 = 0;
			set_eip_linear(pc + 3 +
				       (int64_t)(int32_t)(int16_t)(uint16_t)lm_rd(pc + 1, 2));
		} else
			set_eip_linear(pc + 5 +
				       (int64_t)(int32_t)(uint32_t)lm_rd(pc + 1, 4));
		return STEP_CONTINUE;

	case 0xEB:                      /* jmp rel8 */
		set_eip_linear(pc + 2 + (int64_t)(int8_t)host_byte(pc + 1));
		return STEP_CONTINUE;

	case 0xFF: {                    /* group 5 */
		int reg, is_reg, len, ext;
		uint64_t addr, v;

		if (lm_modrm(pc + 1, &rex, &reg, &is_reg, &addr, &len, 0) < 0)
			return STEP_INVALID;
		ext = reg;
		v = lm_load(is_reg, (host_byte(pc + 1) & 7) | (rex.b << 3), addr, n);
		switch (ext) {
		case 0: lm_store(is_reg, (host_byte(pc + 1) & 7) | (rex.b << 3),
				 addr, n, v + 1); break;
		case 1: lm_store(is_reg, (host_byte(pc + 1) & 7) | (rex.b << 3),
				 addr, n, v - 1); break;
		case 2:                 /* call r/m64 */
			LM_R(R_SP) -= 8;
			lm_wr(LM_R(R_SP), pc + 1 + (uint64_t)len, 8);
			set_eip_linear(v);
			return STEP_CONTINUE;
		case 4:                 /* jmp r/m64 */
			set_eip_linear(v);
			return STEP_CONTINUE;
		case 6:                 /* push r/m64 */
			LM_R(R_SP) -= 8;
			lm_wr(LM_R(R_SP), v, 8);
			break;
		default:
			return STEP_INVALID;
		}
		advance(1 + len);
		return STEP_CONTINUE;
	}

	/* ---- jcc ---- */
	case 0x70: case 0x71: case 0x72: case 0x73:
	case 0x74: case 0x75: case 0x76: case 0x77:
	case 0x78: case 0x79: case 0x7A: case 0x7B:
	case 0x7C: case 0x7D: case 0x7E: case 0x7F: {
		int taken;

		/*
		 * Only CF and ZF are tracked, which is enough for the compares a
		 * firmware writes (equality, unsigned bounds) but means the
		 * signed predicates cannot be exact. They are mapped onto the
		 * unsigned ones they coincide with, and OF-dependent forms (o,
		 * l, g) are treated as "not taken" rather than guessed at --
		 * see the note in docs/OVMF-REQUIREMENTS.md on what this
		 * decoder does not claim.
		 */
		switch (op & 0x0F) {
		case 0x02: case 0x0C: taken = cpu.cf; break;            /* b, l  */
		case 0x03: case 0x0D: taken = !cpu.cf; break;           /* ae, ge */
		case 0x04: case 0x0A: taken = cpu.zf; break;            /* e, p  */
		case 0x05: case 0x0B: taken = !cpu.zf; break;           /* ne, np */
		case 0x06: case 0x0E: taken = cpu.cf || cpu.zf; break;  /* be, le */
		case 0x07: case 0x0F: taken = !cpu.cf && !cpu.zf; break;/* a, g   */
		default: taken = 0; break;                              /* o, s   */
		}
		if (taken)
			set_eip_linear(pc + 2 + (int64_t)(int8_t)host_byte(pc + 1));
		else
			advance(2);
		lm_opsize16 = 0;
		return STEP_CONTINUE;
	}

	/* ---- in/out: the debug console and the UART ---- */
	case 0xE4: case 0xE5: case 0xE6: case 0xE7:
		g_io_width = (op == 0xE4 || op == 0xE6) ? 1 : 4;
		g_io_port = host_byte(pc + 1);
		advance(2);
		lm_io_is_64bit = 1;
		if (op == 0xE4 || op == 0xE5) {
			g_io_in_target = R_AX;
			return STEP_IO_IN;
		}
		return STEP_IO_OUT;

	/*
	 * `in`/`out` with an immediate-sized port. The operand width is
	 * AL, AX or EAX depending on the 66 prefix, and DX (not an imm8)
	 * supplies the port number.
	 *
	 * Hardcoding 4 for the word forms made `66 ed` -- `in ax, dx`,
	 * a two-byte instruction -- request a four-byte port read, which
	 * the VMM cannot satisfy for a 16-bit register pair and reports as
	 * unhandled. The register landed zero-extended from a 2-byte
	 * answer, so the firmware read a device ID as 0 and everything
	 * downstream of that comparison took the wrong branch.
	 */
	case 0xEC: case 0xED: case 0xEE: case 0xEF:
		if (op == 0xEC || op == 0xEE)
			g_io_width = 1;
		else
			g_io_width = lm_opsize16 ? 2 : 4;
		g_io_port = (uint16_t)(LM_R(R_DX) & 0xFFFF);
		advance(1);
		lm_io_is_64bit = 1;
		if (op == 0xEC || op == 0xED) {
			g_io_in_target = R_AX;
			return STEP_IO_IN;
		}
		return STEP_IO_OUT;

	/* ---- string ops, no REP ---- */
	case 0xA4:
		host_wr8(LM_R(R_DI), host_byte(LM_R(R_SI)));
		LM_R(R_SI) += 1;
		LM_R(R_DI) += 1;
		advance(1);
		return STEP_CONTINUE;

	case 0xAA:
		host_wr8(LM_R(R_DI), (uint8_t)LM_R(0));
		LM_R(R_DI) += 1;
		advance(1);
		return STEP_CONTINUE;

	case 0xAB: {
		int bytes = rex.w ? 8 : 4;

		lm_wr(LM_R(R_DI), LM_R(0), bytes);
		LM_R(R_DI) += (uint64_t)bytes;
		advance(1);
		return STEP_CONTINUE;
	}

	case 0xAC:
		LM_R(0) = (LM_R(0) & ~0xFFull) | host_byte(LM_R(R_SI));
		LM_R(R_SI) += 1;
		advance(1);
		return STEP_CONTINUE;

	default:
		lm_opsize16 = 0;
		return STEP_INVALID;
	}
}

static enum step_result step(void)
{
	uint8_t op;

	/*
	 * Long mode is its own decoder, decided before any 32-bit decoding.
	 * See the note at lm_step(): the 32-bit path is what 174 assertions
	 * depend on, and a shared case label is a shared regression.
	 */
	if (cpu.lm)
		return lm_step();

	if (g_prefix16) {
		g_prefix16 = 0;
		g_opsize16 = 1;
	}
	/*
	 * The same deferral as g_prefix16 above, for the address-size prefix.
	 * 0x67 and 0x66 can appear in either order, and whichever comes
	 * second re-enters step() -- so the flag has to survive a re-entry
	 * that carries the other prefix, not be consumed by it.
	 */
	if (g_prefix67) {
		g_prefix67 = 0;
		g_addr32 = 1;
	}
	/*
	 * Consume any 0x67 prefixes before the opcode fetch, so the prefix can
	 * appear on either side of a 0x66 and in any number. Doing it here
	 * rather than in the switch below matters: the switch runs *after*
	 * fetch8(), so a prefix handled there has already had its opcode
	 * consumed and has to fudge the instruction pointer back.
	 */
	if (!cpu.pm) {
		for (;;) {
			uint64_t p67 = lin_at();

			if (mem_rd(p67) != 0x67)
				break;
			g_addr32 = 1;
			advance(1);
		}
	}
	if (g_trace_all == 0 && getenv("FAKEKVM_TRACE"))
		g_trace_all = 1;
	trace_instr();
	op = fetch8();

	/* ---------------- real mode ---------------- */
	if (!cpu.pm) {
		/*
		 * 66 B8+r in 16-bit code.
		 *
		 * The 0x66 prefix flips the operand width away from the segment
		 * default, so in 16-bit code this is `mov r32, imm32` -- six bytes.
		 * This used to be written as the *16*-bit form ("the usual boot-sector
		 * idiom"), which is the opposite of what the prefix means: it loaded
		 * only the low half of a 32-bit register. A bootloader loading a scan
		 * pointer with `mov $0xE0000, %esi` got 0 in ESI and scanned from
		 * address zero, never finding the tables it was looking for.
		 */
		if (g_opsize16 && op >= 0xB8 && op <= 0xBF) {
			cpu.gpr[op - 0xB8] = host_rd32(g_region_gpa +
						       (uint32_t)(at() + 1));
			advance(6);
			g_opsize16 = 0;
			return STEP_CONTINUE;
		}
		if (op >= 0xB8 && op <= 0xBF) {
			cpu.gpr[op - 0xB8] = rd16((uint32_t)(at() + 1));
			advance(3);
			return STEP_CONTINUE;
		}
		switch (op) {
		case 0xFA: /* cli */
			advance(1);
			return STEP_CONTINUE;
		/*
		 * sti in 16-bit mode. Long mode already models it; real mode did
		 * not, so a 16-bit guest that re-enabled interrupts before
		 * waiting for one was told "unsupported opcode" and stopped. The
		 * shim's own interrupt delivery is gated on cpu.iflag, so
		 * without this a real-mode guest could not have been
		 * interrupted at all.
		 */
		case 0xFB: /* sti */
			cpu.iflag = 1;
			advance(1);
			return STEP_CONTINUE;
		case 0x90: /* nop */
			advance(1);
			return STEP_CONTINUE;
		case 0x0F: {
			uint32_t pc = lin_at();   /* linear: operands are guest addresses */
			uint8_t op2 = mem_rd((uint32_t)(pc + 1));
			uint8_t modrm = mem_rd((uint32_t)(pc + 2));

			if (op2 == 0x01 && modrm == 0x16) /* lgdt m16&32, disp16 */
				return do_lgdt();
			/* 0F 01 16 with a 32-bit displacement (what GNU as emits when
			 * it sees a 32-bit section address in 16-bit code). */
			if (op2 == 0x01 && modrm == 0x15)
				return do_lgdt_disp32();
			if (op2 == 0x01 && modrm == 0x1D) /* lidt disp32 */
				return do_lidt_at(pc, 1, 7);
			/*
			 * lgdt/lidt with the real-mode-visible ModRM forms.
			 *
			 * In 16-bit code the operand is a 24-bit (2-byte limit +
			 * 3-byte base) pseudo-descriptor at an address below
			 * 1 MiB, reached through ModRM 0x16 (mod=00, reg=2,
			 * r/m=110: disp16, no base). OVMF's reset path loads a
			 * GDT before switching to flat 32-bit code, so refusing
			 * this stops the firmware before its first C function.
			 */
			/* mov eax, cr0 / mov cr0, eax work the same in both modes.
			 * CR0 lives in g_sregs, because that is what the VMM reads
			 * back through KVM_GET_SREGS to name the guest's mode --
			 * leaving it at 0 made a perfectly good 32-bit HLT report
			 * itself as "real mode". */
			if (op2 == 0x20 && modrm == 0xC0) {
				cpu.gpr[R_AX] = (uint32_t)g_sregs.cr0;
				advance(3);
				return STEP_CONTINUE;
			}
			if (op2 == 0x22 && modrm == 0xC0) {
				g_sregs.cr0 = cpu.gpr[R_AX];
				cpu.pm = (g_sregs.cr0 & 1) != 0;
				advance(3);
				return STEP_CONTINUE;
			}
			/*
			 * 0F B6 / 0F B7 -- movzx, load a byte/word and widen it.
			 *
			 * Real mode reaches these through a 0x66 prefix in most
			 * hand-written 16-bit code ("movzbl (%edi,%ecx),%eax" is
			 * `67 66 0f b6 04 0f`), which is what an OS-style ACPI
			 * checksum loop uses to sum bytes into a 32-bit register.
			 * Without it the guest got through the RSDP scan and then
			 * died on the first byte of the checksum -- "found the
			 * table, cannot read it".
			 */
			if (op2 == 0xB6 || op2 == 0xB7) {
				uint32_t addr = 0;
				int reg, len = 0, width = opsize32() ? 4 : 2;
				uint8_t m = modrm;
				uint32_t v;

				if ((m & 0xC0) == 0xC0) {       /* register source */
					int src = m & 7;

					v = (op2 == 0xB6)
						? (get_r8(src) & 0xFF)
						: (uint32_t)gpr_get16(src);
					reg = (m >> 3) & 7;
					len = 2;   /* 0F + ModRM */
				} else {
					/*
					 * decode_mem_operand(base) reads the ModRM at
					 * base+1 and reports a length measured from base.
					 * The ModRM of a 0F B6 sits at pc+2, so pass
					 * pc+1: that makes its base+1 == pc+2 and its
					 * reported length already counts the 0F as well.
					 */
					if (decode_mem_operand((uint32_t)(pc + 1), &addr,
							       &reg, &len) < 0)
						return STEP_INVALID;
					len += 1;   /* its base was pc+1, one past our 0F */
					v = (op2 == 0xB6) ? host_byte(addr)
							  : host_rd16(addr);
				}
				if (width == 4)
					cpu.gpr[reg] = v;
				else
					cpu.gpr[reg] = (cpu.gpr[reg] & 0xFFFF0000u) |
						       (v & 0xFFFFu);
				g_opsize16 = 0;
				advance(len);
				return STEP_CONTINUE;
			}
			/* 0F 8x is Jcc rel16 in 16-bit code and Jcc rel32 in
			 * 32-bit code; the shared handler picks the width from
			 * the mode, so real mode just falls through to it. */
			if (op2 >= 0x80 && op2 <= 0x8F)
				goto shared;
			/*
			 * lgdt/lidt, sized by the mode.
			 *
			 * 16-bit code loads a 6-byte pseudo-descriptor (16-bit
			 * limit, 24-bit base) through 16-bit addressing; 32-bit
			 * code loads a 10-byte one (16-bit limit, 32-bit base)
			 * through 32-bit addressing. Choosing by cpu.db is not
			 * optional: the 16-bit reader applied to a 32-bit
			 * operand reads the base's third byte as a fourth
			 * limit byte, and the far jump that follows faults on a
			 * table the firmware had just loaded correctly.
			 */
			if (op2 == 0x01 && (((modrm >> 3) & 7) == 2 ||
					    ((modrm >> 3) & 7) == 3)) {
				int is_idt = ((modrm >> 3) & 7) == 3;

				if (!cpu.pm && !cpu.db && !g_opsize16)
					return do_desc16(is_idt);
				return do_desc32(is_idt);
			}
			fprintf(stderr, "fakekvm: real-mode 0F %02x /%d unsupported\n",
				op2, (modrm >> 3) & 7);
			return STEP_INVALID;
		}
		case 0x66: { /* operand-size prefix: next opcode is 32-bit */
			uint32_t pc = lin_at();   /* linear: operands are guest addresses */
			uint8_t op2 = mem_rd((uint32_t)(pc + 1));

			if (op2 == 0xEA) {
				/* pc is the 0x66; hand do_ljmp the prefix address so its
				 * fixed operand offsets line up. */
				return do_ljmp_at(pc, 1);
			}
			if (op2 == 0x83 && mem_rd((uint32_t)(pc + 2)) == 0xC8) {
				cpu.gpr[R_AX] |= mem_rd((uint32_t)(pc + 3));
				advance(4);
				return STEP_CONTINUE;
			}
			/*
			 * 66 B8+r in 16-bit code: a full 32-bit immediate.
			 *
			 * The shared B8 handler returns STEP_INVALID outside
			 * protected mode (that is a deliberate limit for 32-bit
			 * segments), so the 16-bit shape has to be handled here,
			 * where the prefix is still visible. The width flip is the
			 * whole point of 66: the 16-bit default is imm16, so 66
			 * selects imm32 -- OVMF loads CR0 with `66 b8` + 6 bytes.
			 */
			if (op2 >= 0xB8 && op2 <= 0xBF && !cpu.pm && !cpu.db) {
				cpu.gpr[op2 - 0xB8] =
					host_rd32((uint64_t)(pc + 2));
				advance(6);
				return STEP_CONTINUE;
			}
			/*
			 * 66 xx: re-enter step() with the prefix noted.
			 *
			 * This must set g_prefix16, not g_opsize16. The run loop
			 * clears g_opsize16 after every finished instruction (see the
			 * "pending 66 is consumed here" note) unless g_prefix16 marks
			 * the instruction as still being assembled. Assigning
			 * g_opsize16 here and returning made the prefix evaporate
			 * between the 66 and the opcode it applies to, so
			 * `66 83 c6 10` ran as a 16-bit `add si, 0x10`: the scan
			 * pointer in ESI gained 0x10 in its low half only and the
			 * loop restarted every 64 KiB, never reaching the tables.
			 * The MBR relies on this for the 32-bit CR0 read-modify-write
			 * and for 32-bit immediates while still in 16-bit mode.
			 */
			g_prefix16 = 1;
			advance(1);
			return STEP_CONTINUE;
		}
		case 0x3D: { /* cmp ax/eax, imm16/32 */
			uint32_t v = g_opsize16
				? host_rd32(g_region_gpa + (uint32_t)(at() + 1))
				: imm16_at((uint32_t)(at() + 1));

			cpu_cmp(g_opsize16 ? cpu.gpr[R_AX]
					   : (uint32_t)gpr_get16(R_AX), v);
			advance(g_opsize16 ? 5 : 3);
			g_opsize16 = 0;
			return STEP_CONTINUE;
		}
		case 0x31: { /* xor r/m16/32, r16/32 (register form) */
			uint8_t modrm = mem_rd((uint32_t)(at() + 1));

			if ((modrm & 0xC0) != 0xC0)
				return STEP_INVALID;
			if (g_opsize16)
				gpr_set16(modrm & 7, (uint32_t)(gpr_get16(modrm & 7) ^
							       gpr_get16((modrm >> 3) & 7)));
			else
				cpu.gpr[modrm & 7] ^= cpu.gpr[(modrm >> 3) & 7];
			advance(2);
			g_opsize16 = 0;
			return STEP_CONTINUE;
		}
		case 0x8E:
			seg_load16();
			goto shared;
		case 0xB0: case 0xB1: case 0xB2:
		case 0xB3: case 0xB4: case 0xB5: case 0xB6:
		case 0xB7:
			/* mov r8, imm8, handled by the shared switch below;
			 * break the real-mode switch, not the step. */
			goto shared;
		case 0xBA: case 0xBB: {
			/*
			 * mov r16, imm16 in 16-bit code: BA is `mov dx, imm16`, which is
			 * how every port-addressed driver sets up its port. The shared
			 * 32-bit switch owns opcode BA and refuses to run outside
			 * protected mode, so this is the 16-bit form it was missing.
			 *
			 * Two bytes of immediate, not four: reading four consumed the
			 * `mov al, imm8` that followed and the first character of every
			 * line was silently replaced by the next instruction's byte.
			 */
			cpu.gpr[op - 0xB8] = rd16((uint32_t)(at() + 1));
			advance(3);
			return STEP_CONTINUE;
		}
		case 0x0C: /* or al, imm8 */
			gpr_set16(R_AX, (uint32_t)((cpu.gpr[R_AX] & 0xFF) |
						   mem_rd((uint32_t)(at() + 1))));
			advance(2);
			g_opsize16 = 0;
			return STEP_CONTINUE;
		case 0x0D: /* or ax/eax, imm */
			if (g_opsize16) {
				gpr_set16(R_AX, (uint32_t)(gpr_get16(R_AX) |
							   imm16_at((uint32_t)(at() + 1))));
				advance(3);
			} else {
				cpu.gpr[R_AX] |= imm16_at((uint32_t)(at() + 1));
				advance(3);
			}
			g_opsize16 = 0;
			return STEP_CONTINUE;
		case 0xBC: case 0xBD: case 0xBE: case 0xBF: {
			/* mov r32, imm32 in 16-bit code needs the 0x66 prefix,
			 * which is handled below; without it these are movzx/movsx
			 * forms we do not model. */
			return STEP_INVALID;
		}
		/*
		 * C6 /0 and C7 /0 with a memory operand are ordinary stores, and a
		 * real CPU has no trouble with them in real mode. Both were missing
		 * here: the register form was implemented and the memory form fell
		 * through to the default and was reported as an unsupported opcode,
		 * which reads as a decoder gap on the guest's side when it is on
		 * ours. The shared switch below already implements both, so route
		 * them there rather than duplicating the operand decode.
		 */
		case 0xC6: { /* mov r/m8, imm8 */
			uint8_t modrm = mem_rd((uint32_t)(at() + 1));

			if ((modrm & 0xC0) != 0xC0 || ((modrm >> 3) & 7) != 0)
				goto shared;
			cpu.gpr[modrm & 7] =
				(cpu.gpr[modrm & 7] & 0xFFFFFF00u) |
				mem_rd((uint32_t)(at() + 2));
			advance(3);
			return STEP_CONTINUE;
		}
		case 0xC7: { /* mov r/m16/32, imm16/32 (register form) */
			uint8_t modrm = mem_rd((uint32_t)(at() + 1));
			int reg = modrm & 7;

			if ((modrm & 0xC0) != 0xC0)
				goto shared;   /* memory form: shared switch */
			if (((modrm >> 3) & 7) != 0)
				return STEP_INVALID;
			if (g_opsize16) {
				gpr_set16(reg, imm16_at((uint32_t)(at() + 2)));
				advance(4);
			} else {
				cpu.gpr[reg] = host_rd32(g_region_gpa +
							 (uint32_t)(at() + 2));
				advance(6);
			}
			g_opsize16 = 0;
			return STEP_CONTINUE;
		}
		case 0x25: { /* and ax/eax, imm */
			if (g_opsize16) {
				gpr_set16(R_AX, (uint32_t)(gpr_get16(R_AX) &
							   imm16_at((uint32_t)(at() + 1))));
				advance(3);
			} else {
				cpu.gpr[R_AX] &= host_rd32(g_region_gpa +
							   (uint32_t)(at() + 1));
				advance(5);
			}
			g_opsize16 = 0;
			return STEP_CONTINUE;
		}
		case 0x89: { /* mov r/m16/32, r16/32 (register form) */
			uint8_t modrm = mem_rd((uint32_t)(at() + 1));

			if ((modrm & 0xC0) != 0xC0)
				goto shared;   /* memory form: shared switch */
			/*
			 * Same width rule as the loads: in 16-bit code a 66
			 * prefix means 32-bit, not "16-bit". With the old test,
			 * `66 89 f7` (mov %esi, %edi) wrote only DI -- so a
			 * pointer the guest had just found in ESI left EDI at
			 * zero, and every later read in the payload went to
			 * address 0 and came back as zeroes.
			 */
			if (!opsize32())
				gpr_set16(modrm & 7, gpr_get16((modrm >> 3) & 7));
			else
				cpu.gpr[modrm & 7] = cpu.gpr[(modrm >> 3) & 7];
			advance(2);
			g_opsize16 = 0;
			return STEP_CONTINUE;
		}
		case 0xEA:
			return do_ljmp(0);
		default:
			/* lodsb / test / jz / jmp / out / hlt behave the same in
			 * both modes; they are handled by the shared switch below. */
			break;
		}
	}

shared:
	/* ---------------- 32-bit protected mode ---------------- */
	switch (op) {
	/*
	 * FE -- group 4: inc/dec on a byte operand. Missing entirely, so
	 * `incb count` was an unsupported opcode; FF (group 5, below) covers
	 * the 16/32-bit width but not this one. Only /0 and /1 are defined.
	 */
	case 0xFE: {
		uint8_t modrm = mem_rd((uint32_t)(at() + 1));
		int ext = (modrm >> 3) & 7;

		if (ext > 1)
			return STEP_INVALID;
		if ((modrm & 0xC0) == 0xC0) {
			uint8_t v = (uint8_t)cpu.gpr[modrm & 7];

			v = (uint8_t)(ext == 0 ? v + 1 : v - 1);
			cpu.gpr[modrm & 7] = (cpu.gpr[modrm & 7] & 0xFFFFFF00u) | v;
			advance(2);
			return STEP_CONTINUE;
		} else {
			uint32_t addr, v;
			int reg, len;

			if (decode_mem_operand(at(), &addr, &reg, &len) < 0)
				return STEP_INVALID;
			if (!in_ram(addr, 1))
				return STEP_INVALID;
			v = mem_rd(addr);
			v = (uint8_t)(ext == 0 ? v + 1 : v - 1);
			host_wr8(addr, (uint8_t)v);
			advance(len);
			return STEP_CONTINUE;
		}
	}
	case 0xFA: /* cli */
		advance(1);
		return STEP_CONTINUE;
	case 0x90: /* nop */
		advance(1);
		return STEP_CONTINUE;

	case 0x0F: {
		/* eip still points at the 0F byte here, so the escape opcode is at
		 * eip + 1 -- not at() + 1, which would skip a byte and turn every
		 * 0F 85 into a search for the rel32 one byte late. */
		uint8_t op2 = mem_rd((uint32_t)(at() + 1));
		uint8_t modrm = mem_rd((uint32_t)(at() + 2));

		if (op2 == 0x0B) { /* UD2 -> #UD(6) */
			advance(2);
			raise_fault(6, 0);
			return STEP_FAULT;
		}
		/*
		 * `0f a3` bt r/m32, r32 and `0f ab` bts -- the register-source
		 * forms. Same CF-only contract as the immediate form below.
		 */
		if (op2 == 0xA3 || op2 == 0xAB) {
			uint8_t m = modrm;
			int src = (m >> 3) & 7;
			uint32_t v, addr;
			int len;
			unsigned bit = cpu.gpr[src] & 31;
			int is_mem = (m & 0xC0) != 0xC0;
			int keep_bit = (int)bit;

			if (is_mem) {
				if (op2 == 0xAB)
					return STEP_INVALID;   /* no bts to memory yet */
				/*
				 * decode_mem_operand() takes the address of the
				 * opcode byte that owns the ModRM -- here that is
				 * the second byte of the 0F escape, so passing
				 * at() would read the escape itself as a ModRM
				 * and report a length one byte short.
				 */
				if (decode_mem_operand((uint32_t)(at() + 1), &addr,
						       &src, &len) < 0)
					return STEP_INVALID;
				if (!in_ram(addr, 4))
					return STEP_INVALID;
				v = host_rd32(addr);
				cpu.cf = (int)((v >> keep_bit) & 1);
				advance(1 + len);
				return STEP_CONTINUE;
			}
			v = cpu.gpr[m & 7];
			cpu.cf = (int)((v >> bit) & 1);
			if (op2 == 0xAB)
				cpu.gpr[m & 7] = v | (1u << bit);
			advance(3);
			return STEP_CONTINUE;
		}
		/*
		 * `0f c7 /6` -- rdrand.
		 *
		 * The CPUID table does not advertise RDRAND, which is correct for
		 * this machine, but OVMF probes the instruction anyway before
		 * trusting the bit. Real hardware clears CF when the instruction
		 * is unavailable; this fills the register with a fixed value and
		 * sets CF, which is a *successful* rdrand. Nothing here needs a
		 * good random number, only that the firmware's probe cannot hang
		 * on an undecoded instruction.
		 */
		if (op2 == 0xC7 && ((modrm >> 3) & 7) == 6 &&
		    (modrm & 0xC0) == 0xC0) {
			cpu.gpr[modrm & 7] = 0x4D5A0000u;
			cpu.cf = 1;
			advance(3);
			return STEP_CONTINUE;
		}
		/*
		 * `0f ba /4..7` -- bt/bts/btr/btc r/m32, imm8.
		 *
		 * OVMF tests a feature bit with `0f ba e3 1f` (bt ebx, 0x1f) and
		 * then branches on CF, so the bit has to land in CF and nowhere
		 * else. The immediate form is the only one firmware uses here;
		 * the r/m,r form (0F A3/AB/B3/BB) is a separate encoding.
		 */
		if (op2 == 0xBA) {
			int ext = (modrm >> 3) & 7;
			uint32_t v;

			/* /4 bt, /5 bts, /6 btr, /7 btc. bt (/4) is the
			 * read-only probe form and is the one firmware uses
			 * most, so it must not be rejected with the writers. */
			if (ext < 4 || (modrm & 0xC0) != 0xC0)
				return STEP_INVALID;
			v = cpu.gpr[modrm & 7];
			{
				unsigned bit = host_byte(at() + 3) & 31;
				int b = (int)((v >> bit) & 1);

				cpu.cf = b;
				if (ext == 5)      /* bts */
					v |= 1u << bit;
				else if (ext == 6) /* btr */
					v &= ~(1u << bit);
				else if (ext == 7) /* btc */
					v ^= 1u << bit;
				cpu.gpr[modrm & 7] = v;
			}
			advance(4);
			return STEP_CONTINUE;
		}
		/*
		 * cpuid.
		 *
		 * OVMF's second-stage entry checks the vendor string and then the
		 * long-mode bit, so a shim without CPUID stops the firmware at its
		 * first line of C. The answers come from the same table
		 * KVM_GET_SUPPORTED_CPUID publishes, so the guest cannot be told
		 * two different things about itself.
		 */
		if (op2 == 0xA2) {
			cpuid_execute();
			/*
			 * Publish all four results. EBX, ECX and EDX are the
			 * ones the vendor string, the feature words and the
			 * extended-family answers live in, and one of them
			 * being left stale is invisible until the firmware
			 * branches on it -- OVMF tests EDX here for a
			 * hypervisor bit and ECX for the extended leaves.
			 */
			LM_R(0) = cpu.gpr[0];
			LM_R(1) = cpu.gpr[1];
			LM_R(2) = cpu.gpr[2];
			LM_R(3) = cpu.gpr[3];
			advance(2);
			return STEP_CONTINUE;
		}
		/*
		 * lgdt/lidt with any ModRM form, in either mode.
		 *
		 * The three hardcoded shapes below were enough for the payloads
		 * the shim was built for; OVMF reaches lidt as `2e 0f 01 18`
		 * (ModRM 0x18 = [eax], a register-based operand) and every other
		 * form it emits is a different byte. This general path runs first
		 * and leaves those shapes as the fallback they were meant to be.
		 */
		if (op2 == 0x01 && (((modrm >> 3) & 7) == 2 ||
				    ((modrm >> 3) & 7) == 3)) {
			int is_idt = ((modrm >> 3) & 7) == 3;
			int mod = modrm >> 6, rm = modrm & 7;

			if (mod == 3 || (mod == 0 && rm == 6))
				return STEP_INVALID;
			return do_desc32(is_idt);
		}
		if (op2 == 0x01 && modrm == 0x16) /* lgdt m16&32, disp16 */
			return do_lgdt();
		if (op2 == 0x01 && modrm == 0x15) /* lgdt m16&32, disp32 */
			return do_lgdt_disp32();
		/* lidt [disp32]: 0F 01 /3 with SIB 0x25 (no base, no index) so the
		 * operand is a plain absolute address in any mode. */
		if (op2 == 0x01 && modrm == 0x1C &&
		    mem_rd((uint32_t)(at() + 3)) == 0x25)
			return do_lidt_at((uint32_t)(at() + 1), 1, 8);
		/* 0F EA off32:sel16 -- the long-mode far jump, without a 0x66
		 * prefix. paging tells it apart from an ordinary far jump, and
		 * the descriptor has to be the L=1 code segment. Same instruction
		 * as the 66 EA branch below, minus the prefix byte. */
		if (op2 == 0xEA && g_paging) {
			uint32_t target = host_rd32((uint32_t)(at() + 2));
			struct kvm_segment d;

			read_descriptor(g_gdt_base, 1, &d);
			if (!d.present || !d.l) {
				advance(7);
				raise_fault(13, 0x08);
				return STEP_FAULT;
			}
			cpu.eip = target;
			cpu.db = 0;
			cpu.lm = 1;
			return STEP_CONTINUE;
		}
		if (op2 == 0xB6 || op2 == 0xB7) {
			/* movzx r32, r/m8|r/m16 -- the payload reads the staged
			 * signature word with `movzwl 510(%edi), %esi`. */
			uint32_t addr;
			int reg, len;
			uint32_t v;

			if ((modrm & 0xC0) == 0xC0) {
				reg = (modrm >> 3) & 7;
				v = (op2 == 0xB6)
					? (cpu.gpr[modrm & 7] & 0xFF)
					: (gpr_get16(modrm & 7));
				cpu.gpr[reg] = v;
				advance(3);
				return STEP_CONTINUE;
			}
			/* For 0F B6/B7 the escape byte is at cpu.eip and the
			 * ModRM at cpu.eip + 2, so the decoder is handed
			 * cpu.eip + 1 (the 0F position) and the instruction is
			 * one byte longer than the length it reports. */
			if (decode_mem_operand(cpu.eip + 1, &addr, &reg,
					       &len) < 0)
				return STEP_INVALID;
			if (!in_ram(addr, op2 == 0xB7 ? 2u : 1u))
				return STEP_INVALID;
			v = (op2 == 0xB6) ? host_byte(addr) : host_rd16(addr);
			cpu.gpr[reg] = v;
			advance(1 + len);
			return STEP_CONTINUE;
		}
		if (op2 == 0x32) { /* rdmsr */
			if (cpu.gpr[R_CX] == 0xC0000080) {
				cpu.gpr[R_AX] = (uint32_t)g_sregs.efer;
				cpu.gpr[R_DX] = (uint32_t)(g_sregs.efer >> 32);
				advance(2);
				return STEP_CONTINUE;
			}
			return STEP_INVALID;
		}
		if (op2 == 0x30 && modrm == 0xE1) { /* wrmsr, ecx==0xC0000080 */
			advance(2);
			return STEP_CONTINUE;
		}
		if (op2 == 0x30) { /* wrmsr */
			if (cpu.gpr[R_CX] == 0xC0000080) {
				g_sregs.efer = ((uint64_t)cpu.gpr[R_DX] << 32) |
					       cpu.gpr[R_AX];
				advance(2);
				return STEP_CONTINUE;
			}
			return STEP_INVALID;
		}
		if (op2 == 0x01 && modrm == 0x1E) /* lidt m16&32, disp16 */
			return do_lidt_at(at(), 0, 5);
		if (op2 == 0x01 && modrm == 0x1D) /* lidt m16&32, disp32 */
			return do_lidt_at(at(), 1, 7);
		if (op2 == 0x20 && modrm == 0xC0) { /* mov eax, cr0 */
			cpu.gpr[R_AX] = (uint32_t)g_sregs.cr0;
			advance(3);
			return STEP_CONTINUE;
		}
		if (op2 == 0x20 && modrm == 0xE0) { /* mov eax, cr4 */
			cpu.gpr[R_AX] = g_sregs.cr4;
			advance(3);
			return STEP_CONTINUE;
		}
		if (op2 == 0x22 && modrm == 0xE0) { /* mov cr4, eax */
			g_sregs.cr4 = cpu.gpr[R_AX];
			advance(3);
			return STEP_CONTINUE;
		}
		if (op2 == 0x22 && modrm == 0xD8) { /* mov cr3, eax */
			g_sregs.cr3 = cpu.gpr[R_AX];
			advance(3);
			return STEP_CONTINUE;
		}
		if (op2 == 0x22 && modrm == 0xC0) { /* mov cr0, eax */
			uint32_t want = cpu.gpr[R_AX];
			int pg_new = (want & (1u << 31)) != 0;
			int pg_old = (g_sregs.cr0 & (1u << 31)) != 0;

			if (pg_new && !pg_old) {
				/* #GP when the mode-enable bits are inconsistent
				 * or CR3 has no present PML4 -- the exact failure
				 * a real CPU reports. */
				g_sregs.cr0 = want;
				if (!long_mode_ready()) {
					advance(3);
					raise_fault(13, 0);
					return STEP_FAULT;
				}
				g_paging = 1;
			}
			g_sregs.cr0 = want;
			cpu.pm = (want & 1) != 0;
			advance(3);
			return STEP_CONTINUE;
		}
		/* 0F EA: far jump whose target descriptor has L=1. This, not the
		 * CR0 write, is what actually puts the CPU in 64-bit mode. */
		if (op2 >= 0x80 && op2 <= 0x8F) {
			/* Jcc: rel16 in 16-bit code, rel32 in 32-bit code. The width
			 * follows the operand size, so a real-mode driver that jumps
			 * around registers and helpers decodes correctly. */
			int w16 = !cpu.pm && !g_opsize16;
			uint32_t pc = lin_at();   /* linear: operands are guest addresses */
			int32_t rel = w16
				? (int32_t)(int16_t)rd16((uint32_t)(pc + 2))
				: (int32_t)host_rd32(g_region_gpa +
						     (uint32_t)(pc + 2));
			uint32_t next = pc + (w16 ? 4u : 6u);
			int taken;

			g_opsize16 = 0;
			switch (op2) {
			case 0x84: taken = cpu.zf; break;               /* je  */
			case 0x85: taken = !cpu.zf; break;              /* jne */
			case 0x82: taken = cpu.cf; break;               /* jb  */
			case 0x87: taken = !cpu.cf; break;              /* ja  */
			case 0x86: taken = cpu.cf || cpu.zf; break;     /* jbe */
			case 0x83: taken = !cpu.cf && !cpu.zf; break;   /* jae */
			default: return STEP_INVALID;
			}
			if (taken)
				set_eip_linear(next + (int64_t)rel);
			else
				set_eip_linear(next);
			return STEP_CONTINUE;
		}
		if (op2 == 0xEA && g_paging) {
			uint32_t target = host_rd32(g_region_gpa +
						    (uint32_t)(at() + 2));
			struct kvm_segment d;

			read_descriptor(g_gdt_base, 1, &d);
			if (!d.present || !d.l) {
				advance(8);
				raise_fault(13, 0x08);
				return STEP_FAULT;
			}
			cpu.eip = target;
			cpu.db = 0;
			cpu.lm = 1;
			return STEP_CONTINUE;
		}
		return STEP_INVALID;
	}

	case 0x25: /* and eax, imm32 */
		cpu.gpr[R_AX] &= host_rd32((uint32_t)(at() + 1));
		advance(5);
		g_opsize16 = 0;
		return STEP_CONTINUE;

	case 0x03: { /* add r32, r/m32 */
		uint32_t addr;
		int reg, len;

		if (decode_mem_operand(at(), &addr, &reg, &len) < 0)
			return STEP_INVALID;
		if (!in_ram(addr, 4))
			return STEP_INVALID;
		cpu.gpr[reg] += host_rd32(addr);
		advance(len);
		return STEP_CONTINUE;
	}

	case 0x0D: /* or eax, imm32 (the "set CR0.PG" idiom) */
		cpu.gpr[R_AX] |= host_rd32((uint32_t)(at() + 1));
		advance(5);
		return STEP_CONTINUE;

	case 0x67:
		/*
		 * Unreachable: 0x67 is consumed in step() before the opcode fetch.
		 * Reaching here means the prefix was fetched as an opcode, which
		 * would leave the instruction pointer mid-prefix -- fail loudly
		 * instead of spinning.
		 */
		return STEP_INVALID;

	case 0x8B: { /* mov r32/r16, r/m32/r/m16 */
		uint32_t addr;
		int reg, len, width;

		/*
		 * The width is decided by opsize32(), not by "g_opsize16 means
		 * 32-bit". A 66 prefix flips the operand width away from the
		 * *code segment* default, and this decoder serves both 16-bit
		 * real mode and 32-bit protected mode. Reading g_opsize16 as
		 * "32-bit" here made `67 66 8b 06` -- the 32-bit load in the
		 * ACPI scan loop -- a 16-bit load, so EAX kept only the low
		 * half of the signature ("SD" of "DSDT"). Every signature
		 * compare then failed and the guest reported no ACPI on a
		 * machine whose tables were perfectly good.
		 */
		width = opsize32() ? 4 : 2;
		if (decode_mem_operand(at(), &addr, &reg, &len) < 0)
			return STEP_INVALID;
		g_opsize16 = 0;
		if (!in_ram(addr, (unsigned)width)) {   /* device register */
			g_mmio_addr = addr;
			g_mmio_len = width;
			g_mmio_reg_src = reg;
			advance(len);
			return STEP_MMIO_READ;
		}
		if (width == 2)
			cpu.gpr[reg] = (cpu.gpr[reg] & 0xFFFF0000u) |
				       host_rd16(addr);
		else
			cpu.gpr[reg] = host_rd32(addr);
		advance(len);
		return STEP_CONTINUE;
	}

	case 0x30:   /* xor r/m8, r8 */
	case 0x32: { /* xor r8, r/m8 -- `xor al, al` is how a boot sector zeroes AL */
		uint8_t modrm = mem_rd((uint32_t)(at() + 1));

		if ((modrm & 0xC0) != 0xC0)
			return STEP_INVALID;
		if (op == 0x30) {
			uint32_t v = get_r8(modrm & 7) ^ get_r8((modrm >> 3) & 7);

			set_r8(modrm & 7, v);
			cpu.zf = (v == 0);
		} else {
			uint32_t v = get_r8((modrm >> 3) & 7) ^ get_r8(modrm & 7);

			set_r8((modrm >> 3) & 7, v);
			cpu.zf = (v == 0);
		}
		cpu.cf = 0;
		advance(2);
		return STEP_CONTINUE;
	}

	case 0x88:   /* mov r/m8, r8 */
	case 0x8A: { /* mov r8, r/m8 */
		uint32_t addr;
		int reg, len;
		uint8_t modrm = mem_rd((uint32_t)(at() + 1));

		if ((modrm & 0xC0) == 0xC0) {
			if (op == 0x88)
				set_r8(modrm & 7, get_r8((modrm >> 3) & 7));
			else
				set_r8((modrm >> 3) & 7, get_r8(modrm & 7));
			advance(2);
			return STEP_CONTINUE;
		}
		if (decode_mem_operand(at(), &addr, &reg, &len) < 0)
			return STEP_INVALID;
		if (!in_ram(addr, 1)) {         /* device register */
			g_mmio_addr = addr;
			g_mmio_len = 1;
			g_mmio_reg_src = reg;
			advance(len);
			if (op == 0x88)
				return STEP_MMIO_WRITE;
			return STEP_MMIO_READ;
		}
		if (op == 0x88)
			host_wr8(addr, (uint8_t)get_r8(reg));
		else {
			set_r8(reg, host_byte(addr));
		}
		advance(len);
		return STEP_CONTINUE;
	}

	case 0x31: { /* xor r/m32, r32 (register form) */
		uint8_t modrm = mem_rd((uint32_t)(at() + 1));

		if ((modrm & 0xC0) != 0xC0)
			return STEP_INVALID;
		cpu.gpr[modrm & 7] ^= cpu.gpr[(modrm >> 3) & 7];
		advance(2);
		return STEP_CONTINUE;
	}

	case 0x3D: /* cmp eax/ax, imm32/imm16 */
		if (!cpu.pm)
			return STEP_INVALID;
		if (g_opsize16) {
			g_opsize16 = 0;
			cpu_cmp(cpu.gpr[R_AX] & 0xFFFFu,
				imm16_at((uint32_t)(at() + 1)));
			advance(3);
			return STEP_CONTINUE;
		}
		cpu_cmp(cpu.gpr[R_AX], host_rd32((uint32_t)(at() + 1)));
		advance(5);
		return STEP_CONTINUE;

	case 0x83: /* group 1 with imm8: and/or/add/sub/xor/cmp r32, imm8 */
		/*
		 * Real mode reaches here too: a 16-bit bootloader doing
		 * `add $16, %si` to walk memory has no other encoding, and 0x81
		 * (imm32) is both wasteful and awkward from 16-bit code. The
		 * operand width follows the mode -- 16 bits here, 32 in
		 * protected mode -- which is what the register-form branch below
		 * now selects on.
		 */
		{
			uint8_t modrm = mem_rd((uint32_t)(at() + 1));
			/* imm8 is sign-extended to the operand size, which is the
			 * whole reason `cmp $0xFFFFFFFF, %eax` assembles to 83 F8
			 * FF rather than to 3D. Zero-extending it made -1 compare
			 * as +255, so a payload checking a 32-bit id against
			 * 0xFFFFFFFF took the failure branch every time. */
			uint32_t imm = (uint32_t)(int32_t)(int8_t)
				mem_rd((uint32_t)(at() + 2));
			int reg = modrm & 7;
			int ext = (modrm >> 3) & 7;
			uint32_t addr;
			int len;

			/*
			 * A memory operand is common in firmware -- OVMF's 32-bit
			 * PIC setup runs `83 78 24 00`, cmp dword [eax+0x24], 0,
			 * to walk a descriptor chain -- so the imm8 must not be
			 * read at a fixed offset from the opcode. decode_mem_operand
			 * reports where it really starts, and ld/st go through
			 * in_ram() so an unbacked address is a clean failure rather
			 * than a host read.
			 */
			if ((modrm & 0xC0) != 0xC0) {
				if (op != 0x83)
					return STEP_INVALID;
				if (decode_mem_operand(at(), &addr, &reg, &len) < 0)
					return STEP_INVALID;
				if (!in_ram(addr, 4))
					return STEP_INVALID;
				imm = (uint32_t)(int32_t)(int8_t)
					mem_rd((uint32_t)(at() + len));
				switch (ext) {
				case 7: cpu_cmp(host_rd32(addr), imm); break;
				case 1: host_wr32(addr, host_rd32(addr) | imm); break;
				case 0: host_wr32(addr, host_rd32(addr) + imm); break;
				case 5: host_wr32(addr, host_rd32(addr) - imm); break;
				case 4: host_wr32(addr, host_rd32(addr) & imm); break;
				case 6: host_wr32(addr, host_rd32(addr) ^ imm); break;
				default: return STEP_INVALID;
				}
				advance(len + 1);
				return STEP_CONTINUE;
			}
			/*
			 * Register form.
			 *
			 * The operand is 16 bits wide when the instruction has no 0x66,
			 * and 32 when it has one -- in real mode as much as in protected
			 * mode. Width follows the *prefix*, not the CPU mode: a bootloader
			 * scanning ACPI memory writes `66 83 c6 10` (add $16, %esi) and a
			 * 16-bit add loses the high half of ESI, so the scan silently
			 * restarts at 0 every 64 KiB and never reaches the tables.
			 *
			 * g_opsize16 is the accumulated prefix state and is the only thing
			 * that knows which of the two this is.
			 */
			if (!cpu.pm && !opsize32()) {
				uint32_t v = gpr_get16(reg);

				switch (ext) {
				case 7: cpu_cmp(v, imm); break;
				case 1: gpr_set16(reg, v | imm); break;
				case 0: gpr_set16(reg, v + imm); break;
				case 5: gpr_set16(reg, v - imm); break;
				case 4: gpr_set16(reg, v & imm); break;
				case 6: gpr_set16(reg, v ^ imm); break;
				default: return STEP_INVALID;
				}
				advance(3);
				return STEP_CONTINUE;
			}
			switch (ext) {
			case 7: cpu_cmp(cpu.gpr[reg], imm); break;    /* cmp */
			case 1: cpu.gpr[reg] |= imm; break;           /* or  */
			case 0: cpu.gpr[reg] += imm; break;           /* add */
			case 5: cpu.gpr[reg] -= imm; break;           /* sub */
			case 4: cpu.gpr[reg] &= imm; break;           /* xor */
			case 6: cpu.gpr[reg] ^= imm; break;
			default: return STEP_INVALID;
			}
			g_opsize16 = 0;
			advance(3);
			return STEP_CONTINUE;
		}

	/*
	 * The byte accumulator-immediate forms: `24` and al,imm8, `2C` sub,
	 * `34` xor. 3C (cmp) has a case of its own below, and 04/0C are handled
	 * with the word/dword forms.
	 *
	 * OVMF masks a byte out of a word with `24` while it decodes its own
	 * address-space descriptors, so these are not optional.
	 */
	case 0x24: case 0x2C: case 0x34: {
		uint32_t pc = lin_at();
		uint32_t imm = host_byte(pc + 1);
		uint32_t a = cpu.gpr[R_AX] & 0xFF;

		switch (op) {
		case 0x24: a &= imm; break;
		case 0x2C: a -= imm; break;
		case 0x34: a ^= imm; break;
		}
		cpu.gpr[R_AX] = (cpu.gpr[R_AX] & 0xFFFFFF00u) | (a & 0xFF);
		advance(2);
		return STEP_CONTINUE;
	}

	case 0x3C: { /* cmp al, imm8: the byte half of the group-1 family. A hex
		     * printer compares a digit against 10 before turning it into
		     * 'a'..'f', so the flags must come from the low byte only. It
		     * is also how a real-mode serial driver checks a divisor latch. */
		uint32_t imm = mem_rd((uint32_t)(at() + 1));

		cpu_cmp(cpu.gpr[R_AX] & 0xFF, imm);
		advance(2);
		return STEP_CONTINUE;
	}

	case 0xB8: case 0xB9: case 0xBA: case 0xBB: /* mov r32, imm32 */
	case 0xBC: case 0xBD: case 0xBE: case 0xBF: {
		int r = op - 0xB8;

		if (!cpu.pm)
			return STEP_INVALID;

		/* With 0x66 the immediate is 16 bits: `66 B8 imm16` is the
		 * second half of the `mov eax, imm32` a boot sector writes while
		 * still in 16-bit mode, and it targets the low half only. */
		if (g_opsize16) {
			gpr_set16(r, imm16_at((uint32_t)(at() + 1)));
			advance(3);
		} else {
			cpu.gpr[r] = host_rd32((uint32_t)(at() + 1));
			advance(5);
		}
		g_opsize16 = 0;
		return STEP_CONTINUE;
	}

	/*
	 * Segment-override prefixes.
	 *
	 * ES/CS/SS/DS/FS/GS are all flat here, and the one segment with a
	 * non-zero base -- CS in the F-segment -- is reached by branches, not by
	 * an override. So the prefix changes nothing, and consuming it is the
	 * whole job. OVMF emits 2E (CS override) inside its reset path, so
	 * refusing it stopped the firmware three instructions in.
	 */
	case 0x26: case 0x2E: case 0x36: case 0x3E:
	case 0x64: case 0x65:
		switch (op) {
		case 0x26: g_seg_override = 1; break;   /* ES */
		case 0x2E: g_seg_override = 2; break;   /* CS */
		case 0x36: g_seg_override = 3; break;   /* SS */
		case 0x3E: g_seg_override = 4; break;   /* DS */
		default:   g_seg_override = 0; break;   /* FS/GS: flat here */
		}
		advance(1);
		return STEP_CONTINUE;

	case 0x66: { /* operand-size prefix */
		uint32_t pc = lin_at();   /* linear: operands are guest addresses */
		uint8_t op2 = mem_rd((uint32_t)(pc + 1));

		/*
		 * 66 B8+r: one instruction, and the immediate width is what the
		 * 66 prefix *switches away from* the default.
		 *
		 * In 32-bit code the default is imm32, so 66 makes it imm16.
		 * In 16-bit code the default is imm16, so 66 makes it imm32 --
		 * and the whole 32-bit value is loaded, zero-extended into the
		 * (still 32-bit here) register. OVMF's reset path runs
		 * `66 b8 23 00 00 00` = mov eax, 0x23 in 16-bit code; decoding
		 * it as imm16 loaded 0x0023 and then executed `00 00` as `add
		 * [bx+si], al`, which is silent corruption rather than a fault.
		 */
		if (op2 >= 0xB8 && op2 <= 0xBF) {
			gpr_set16(op2 - 0xB8, imm16_at((uint32_t)(pc + 2)));
			advance(4);
			return STEP_CONTINUE;
		}
		/* 66 EF / 66 EE: a 16-bit (or byte) port write. These must come
		 * before the generic "the next opcode is 16-bit" branch below. */
		if (op2 == 0xEF) {
			g_io_width = 2;
			g_io_port = (uint16_t)(cpu.gpr[R_DX] & 0xFFFF);
			advance(2);
			return STEP_IO_OUT;
		}
		if (op2 == 0xEC) { /* 66 EC: in al, dx -- byte, but the prefix
				    * must not be left pending for the next
				    * instruction's decode */ 
			g_io_width = 1;
			g_io_port = (uint16_t)(cpu.gpr[R_DX] & 0xFFFF);
			g_io_in_target = R_AX;
			g_opsize16 = 0;
			advance(2);
			return STEP_IO_IN;
		}
		if (op2 == 0xED) { /* 66 ED: in eax, dx */
			g_io_width = 4;
			g_io_port = (uint16_t)(cpu.gpr[R_DX] & 0xFFFF);
			g_io_in_target = R_AX;
			g_opsize16 = 0;
			advance(2);
			return STEP_IO_IN;
		}
		if (op2 == 0xEE) {
			g_io_width = 1;
			g_io_port = (uint16_t)(cpu.gpr[R_DX] & 0xFFFF);
			advance(2);
			return STEP_IO_OUT;
		}
		if (op2 != 0x0F && op2 != 0xEA && op2 != 0x83 &&
		    !(op2 >= 0xB8 && op2 <= 0xBF)) {
			/* 66 with any other opcode: let the prefix be applied by
			 * the next step(), which is where the operand width is
			 * folded in. B8-BF and 83 have their own handlers below
			 * (the immediate is 16 bits, so the prefix cannot simply
			 * be handed to the next instruction). */
			g_prefix16 = 1;
			advance(1);
			return STEP_CONTINUE;
		}
		if (op2 == 0x0F && mem_rd((uint32_t)(pc + 2)) == 0x01 &&
		    mem_rd((uint32_t)(pc + 3)) == 0x1D) /* 66 0F 01 1D lidt */
			return do_lidt_at((uint32_t)(pc + 1), 1, 7);
		if (op2 == 0xEA && g_paging) {
			/* 66 EA off32:sel16 with paging on: the long-mode
			 * transition, whose target selector is the 64-bit code
			 * segment (L=1). Without paging the very same encoding
			 * is the ordinary real -> protected far jump, which
			 * do_ljmp() models; borrowing this branch for it made
			 * every 32-bit-only GDT fail with #GP(0x08). */
			uint32_t target = host_rd32(g_region_gpa +
						    (uint32_t)(pc + 3));
			struct kvm_segment d;

			read_descriptor(g_gdt_base, 1, &d);
			if (!d.present || !d.l) {
				advance(8);
				raise_fault(13, 0x08);
				return STEP_FAULT;
			}
			cpu.eip = target;
			cpu.db = 0;
			cpu.lm = 1;
			return STEP_CONTINUE;
		}
		if (op2 == 0xEA)
			return do_ljmp(1);
		/*
		 * 66 B8+r.
		 *
		 * In 16-bit code the 0x66 prefix selects a *32*-bit operand, so this
		 * is `mov esi, imm32` -- six bytes, not four. Treating it as
		 * `mov si, imm16` is how a bootloader that loads a 32-bit scan
		 * pointer ends up with only its low half: `mov $0xE0000, %esi`
		 * became `mov $0, %si`, and the scan started at address zero.
		 *
		 * The imm32 form is what makes memory above 64 KiB reachable from
		 * 16-bit code at all, so it is not an optional encoding.
		 */
		if (op2 >= 0xB8 && op2 <= 0xBF) {
			cpu.gpr[op2 - 0xB8] = host_rd32(g_region_gpa +
							(uint32_t)(pc + 2));
			advance(6);
			return STEP_CONTINUE;
		}
		if (op2 == 0x83) {
			/*
			 * 66 83 /x ib.
			 *
			 * In 16-bit code the 0x66 prefix selects a *32*-bit operand,
			 * so this is `add esi, 16`, not `add si, 16`. Writing the
			 * 16-bit form here was a real bug with a very quiet symptom: a
			 * bootloader scanning memory above 64 KiB increments a 32-bit
			 * pointer, the high half is dropped, and the scan restarts
			 * from 0 every 64 KiB -- so it never reaches the ACPI tables
			 * and reports "no ACPI" on a machine that has them.
			 *
			 * Only the register form is handled; a memory operand would
			 * need the addressing-size rules and no caller has needed one.
			 */
			uint8_t modrm = mem_rd((uint32_t)(pc + 2));
			uint32_t imm = (uint32_t)(int32_t)(int8_t)
				mem_rd((uint32_t)(pc + 3));
			int reg = modrm & 7;

			if ((modrm & 0xC0) != 0xC0)
				return STEP_INVALID;
			/*
			 * Which way the prefix flips the width depends on the mode
			 * this instruction runs in, and this label serves both. In
			 * 16-bit code 66 selects 32 bits; in 32-bit code it selects
			 * 16. Handling only the 32-bit form was wrong for the second
			 * case: `66 83 f8 03` in a 32-bit payload is `cmp ax, 3`,
			 * and running it against the whole register cleared the
			 * upper half of a value the guest was still using.
			 */
			if (!opsize32()) {
				uint32_t v = gpr_get16(reg);

				switch ((modrm >> 3) & 7) {
				case 7: cpu_cmp(v, imm & 0xFFFF); break;
				case 1: gpr_set16(reg, v | imm); break;
				case 0: gpr_set16(reg, v + imm); break;
				case 5: gpr_set16(reg, v - imm); break;
				case 4: gpr_set16(reg, v & imm); break;
				default: return STEP_INVALID;
				}
				/*
				 * Four bytes here, not three: this branch is entered
				 * through the *shared* 0x66 label, where EIP still
				 * points at the 0x66 itself. The real-mode handler
				 * further up has already stepped past its prefix, which
				 * is why the neighbouring 32-bit path counts three.
				 */
				advance(4);
				return STEP_CONTINUE;
			}
			switch ((modrm >> 3) & 7) {
			case 7: cpu_cmp(cpu.gpr[reg], imm); break;
			case 1: cpu.gpr[reg] |= imm; break;
			case 0: cpu.gpr[reg] += imm; break;
			case 5: cpu.gpr[reg] -= imm; break;
			case 4: cpu.gpr[reg] &= imm; break;
			default: return STEP_INVALID;
			}
			/*
			 * Four bytes: the 0x66, the 0x83, the ModRM and the imm8.
			 * EIP still points at the 0x66 when this label is reached,
			 * so counting three would step over the first byte of the
			 * next instruction and execute its middle.
			 */
			advance(4);
			return STEP_CONTINUE;
		}
		if (op2 == 0xBA) { /* mov dx, imm16 */
			cpu.gpr[R_DX] = rd16((uint32_t)(pc + 2));
			advance(4);
			return STEP_CONTINUE;
		}
		return STEP_INVALID;
	}

	case 0xEA: /* ljmp ptr32:16 */
		/*
		 * One path for every far jump, in every mode.
		 *
		 * This used to special-case 32-bit code with paging on, assuming
		 * the selector was index 1 of the GDT -- which was true of the
		 * payload that motivated it and of nothing else. OVMF loads a
		 * 64-bit code segment at index 7 and jumps to it from 32-bit code
		 * with paging still off, and the hardcoded selector made that jump
		 * fault on a descriptor the firmware had loaded perfectly well.
		 */
		return do_ljmp(0);

	case 0xB0: case 0xB1: case 0xB2: case 0xB3: /* mov r8, imm8 */
	case 0xB4: case 0xB5: case 0xB6: case 0xB7:
		/* B4-B7 are AH/CH/DH/BH, not SP/BP/SI/DI: `mov al, 0x83` and
		 * `mov ah, 0x20` must not land in the same byte. Writing the low
		 * half of the GPR for both turned a driver's `mov ah, al` byte
		 * save into a no-op. */
			set_r8(op - 0xB0, mem_rd((uint32_t)(at() + 1)));
		/*
		 * `mov r8, imm8` is unaffected by the operand-size prefix: B0 is
		 * always a byte move. Leaving g_opsize16 set here made the *next*
		 * instruction decode two bytes wide -- and since set_r8 already
		 * handles the byte register correctly, the only effect was that a
		 * following `outb` sent the wrong byte, because EAX's high half still
		 * held the previous comparison's immediate.
		 */
		g_opsize16 = 0;
		advance(2);
		return STEP_CONTINUE;

	case 0x8E: { /* mov Sreg, r/m16 (register form) */
		enum { ES = 0, CS = 1, SS = 2, DS = 3, FS = 4, GS = 5 };
		uint8_t modrm = mem_rd((uint32_t)(at() + 1));
		int seg = (modrm >> 3) & 7;
		int reg = modrm & 7;
		uint16_t sel = (uint16_t)cpu.gpr[reg];
		struct kvm_segment sd;


		/* In real mode a selector is just a segment number: base =
		 * selector*16, 64 KiB limit. The boot MBR uses exactly this to
		 * load DS/SS with 0 before it touches the GDT. */
		if (!cpu.pm) {
			advance(2);
			return STEP_CONTINUE;
		}

		(void)ES;
		if (seg == CS) /* loading CS needs a far jump */
			return STEP_INVALID;
		/* The selector must name a 32-bit data descriptor inside the
		 * guest's own GDT; anything else is a genuine #GP(sel). */
		if (!g_gdt_valid || sel == 0 || sel + 7 > g_gdt_limit) {
			advance(2);
			raise_fault(13, sel);
			return STEP_FAULT;
		}
		read_descriptor(g_gdt_base, sel >> 3, &sd);
		/* D=1 (32-bit) is what our payloads use; the boot MBR briefly loads
		 * 16-bit data selectors while switching modes, which is equally
		 * legal, so D is not required -- only that it is not a code/L
		 * descriptor. */
		if (!sd.present || !sd.s || sd.l || (sd.type & 0x08)) {
			advance(2);
			raise_fault(13, sel);
			return STEP_FAULT;
		}
		advance(2);
		return STEP_CONTINUE;
	}

	/*
	 * The accumulator-immediate forms still missing: `2D` sub eax,imm32,
	 * `05` add, `35` xor.
	 *
	 * OVMF emits these while it sizes the address space: `2d 00 10 00 00`
	 * then `3d 00 00 00 ff` is the classic "does the top of RAM wrap"
	 * probe. 0D and 25 already have cases of their own below, so they are
	 * deliberately absent here -- a duplicate case label would not compile,
	 * and silently shadowing one would be worse.
	 */
	case 0x2D: case 0x05: case 0x35: {
		uint64_t pc = lin_at();
		uint32_t imm = host_rd32(pc + 1);
		uint32_t a = cpu.gpr[R_AX];

		switch (op) {
		case 0x2D: cpu_cmp(a, imm); cpu.gpr[R_AX] = a - imm; break;
		case 0x05: cpu.gpr[R_AX] = a + imm; break;
		case 0x35: cpu.gpr[R_AX] = a ^ imm; break;
		}
		advance(5);
		return STEP_CONTINUE;
	}

	case 0xA0: case 0xA1: case 0xA2: case 0xA3: {
		if (getenv("FAKEKVM_TRACE_MOFFS"))
			fprintf(stderr, "moffs: op=%02x pc=%08x ops16=%d bytes="
				"%02x %02x %02x %02x %02x\n", op,
				(unsigned)cpu.eip, g_opsize16,
				mem_rd((uint32_t)cpu.eip),
				mem_rd((uint32_t)(at() + 1)),
				mem_rd((uint32_t)(at() + 2)),
				mem_rd((uint32_t)(at() + 3)),
				mem_rd((uint32_t)(at() + 4)));
		/*
		 * moffs forms: an absolute address with no ModRM.
		 *
		 * The address size is the operand size here: 16 bits by default in
		 * real mode, 32 bits in protected or long mode unless 67 overrides
		 * it. Always reading four bytes made `movb got, %al` (A0 with a
		 * 16-bit displacement) swallow the following opcode as the top
		 * half of its address, and the guest then jumped into data. The
		 * displacement size and the instruction length move together --
		 * 3 bytes for A0..A3 with a disp16, 5 with a disp32 -- so both
		 * are chosen from the same condition.
		 */
		int addr16 = !cpu.pm && !cpu.lm && !g_addrsize32;
		uint32_t addr = addr16 ? (uint32_t)host_rd16((uint32_t)(at() + 1))
				       : host_rd32((uint32_t)(at() + 1));
		int insn_len = addr16 ? 3 : 5;
		int width = (g_opsize16 ? 2 : 4);

		g_opsize16 = 0;
		if (op == 0xA0 || op == 0xA2) {          /* byte, al */
			if (!in_ram(addr, 1)) {
				g_mmio_addr = addr;
				g_mmio_len = 1;
				g_mmio_reg_src = R_AX;
				advance(5);
				return (op == 0xA0) ? STEP_MMIO_READ
						    : STEP_MMIO_WRITE;
			}
			if (op == 0xA0)
				cpu.gpr[R_AX] = (cpu.gpr[R_AX] & 0xFFFFFF00u) |
					       host_byte(addr);
			else
				host_wr8(addr, (uint8_t)cpu.gpr[R_AX]);
			advance(insn_len);
			return STEP_CONTINUE;
		}
		if (!in_ram(addr, (unsigned)width)) {
			g_mmio_addr = addr;
			g_mmio_len = width;
			g_mmio_reg_src = R_AX;
			advance(5);
			return (op == 0xA1) ? STEP_MMIO_READ : STEP_MMIO_WRITE;
		}
		if (op == 0xA1) {
			if (width == 2)
				cpu.gpr[R_AX] = (cpu.gpr[R_AX] & 0xFFFF0000u) |
					       host_rd16(addr);
			else
				cpu.gpr[R_AX] = host_rd32(addr);
		} else {
			if (width == 2)
				host_wr16(addr, (uint16_t)cpu.gpr[R_AX]);
			else
				host_wr32(addr, cpu.gpr[R_AX]);
		}
		advance(5);
		return STEP_CONTINUE;
	}

	case 0xAC: /* lodsb: only AL changes */
		cpu.gpr[R_AX] = (cpu.gpr[R_AX] & 0xFFFFFF00u) |
				mem_rd(cpu.gpr[R_SI]);
		cpu.gpr[R_SI]++;
		advance(1);
		return STEP_CONTINUE;

	case 0xA8: { /* test al, imm8: a UART driver masks LSR against THRE.
		     * Mode-independent, so no cpu.pm guard: real-mode drivers do
		     * this before anything else runs. */
		uint32_t imm = mem_rd((uint32_t)(at() + 1));

		cpu.zf = ((cpu.gpr[R_AX] & 0xFF & imm) == 0);
		cpu.cf = 0;
		advance(2);
		return STEP_CONTINUE;
	}

	case 0xF6: { /* group 3, r/m8 with imm8: test /0 (not /x!) */
		uint8_t modrm = mem_rd((uint32_t)(at() + 1));
		uint32_t imm;
		uint32_t v;

		if ((modrm >> 3) & 7)
			return STEP_INVALID;
		if ((modrm & 0xC0) == 0xC0) {
			imm = mem_rd((uint32_t)(at() + 2));
			v = cpu.gpr[modrm & 7] & 0xFF;
			advance(3);
		} else {
			uint32_t addr;
			int reg, len;

			if (decode_mem_operand(at(), &addr, &reg, &len) < 0)
				return STEP_INVALID;
			if (!in_ram(addr, 1) || !in_ram((uint32_t)(addr + 1), 1))
				return STEP_INVALID;
			imm = host_byte(addr + 1);
			v = host_byte(addr);
			advance(len + 1);
		}
		cpu.zf = ((v & imm) == 0);
		cpu.cf = 0;
		return STEP_CONTINUE;
	}

	case 0x84: { /* test r/m8, r8 (register form) */
		uint8_t m = mem_rd((uint32_t)(at() + 1));
		uint32_t v;

		/*
		 * Generalised from `test al, al` only. A checksum loop ends with
		 * `testb %bl, %bl; jz` on whichever byte register it happened to
		 * accumulate into, and refusing every ModRM but 0xC0 made the
		 * guest stop one instruction short of reporting its result.
		 */
		if ((m & 0xC0) != 0xC0)
			return STEP_INVALID;
		v = get_r8(m & 7) & get_r8((m >> 3) & 7);
		cpu.zf = (v == 0);
		cpu.cf = 0;
		cpu.sf = ((v & 0x80) != 0);
		advance(2);
		return STEP_CONTINUE;
	}

	case 0xE2: { /* loop rel8: dec ecx, branch while nonzero */
		int8_t rel = (int8_t)mem_rd((uint32_t)(at() + 1));

		cpu.gpr[R_CX]--;
		if (cpu.gpr[R_CX] != 0)
			set_eip_linear(at() + 2 + (int64_t)rel);
		else
			advance(2);
		return STEP_CONTINUE;
	}

	/*
	 * The whole Jcc rel8 block, one case.
	 *
	 * Each condition used to be spelled out individually, which covered
	 * the four or five the payloads happened to use. Firmware uses the
	 * signed ones: `jl` at the end of a compare-and-count loop, `jle` for a
	 * bounded table walk. Resolving the condition from the encoding keeps
	 * every one of them consistent with the flags the arithmetic set.
	 */
	case 0x70: case 0x71: case 0x72: case 0x73:
	case 0x74: case 0x75: case 0x76: case 0x77:
	case 0x78: case 0x79: case 0x7A: case 0x7B:
	case 0x7C: case 0x7D: case 0x7E: case 0x7F:
		return jcc_rel8(op - 0x70);

	case 0xEB: { /* jmp rel8 */
		int8_t rel = (int8_t)mem_rd((uint32_t)(at() + 1));

		set_eip_linear(at() + 2 + (int64_t)rel);
		return STEP_CONTINUE;
	}

	/* push/pop r32: all eight registers, because a real routine saves
	 * whatever it clobbers and the payload uses ebx/edi as well as eax/edx. */
	/*
	 * iret in real mode. An interrupt handler ends with it, and without it
	 * the shim walked into the handler's own bytes on return.
	 *
	 * The frame deliver_irq() pushes is IP, CS, FLAGS as 16-bit words -- the
	 * same three the real instruction pops, which is why injecting an
	 * interrupt into 16-bit code works at all here.
	 */
	case 0xCF: {
		uint16_t sp = (uint16_t)(cpu.gpr[R_SP] & 0xFFFFu);
		uint16_t ip = host_rd16(sp);
		uint16_t cs = host_rd16((uint16_t)(sp + 2u));
		uint16_t fl = host_rd16((uint16_t)(sp + 4u));

		cpu.gpr[R_SP] = (cpu.gpr[R_SP] & 0xFFFF0000u) |
				(uint16_t)(sp + 6u);
		cpu.zf = (fl >> 6) & 1;
		cpu.cf = fl & 1;
		cpu.sf = (fl >> 7) & 1;
		cpu.of = (fl >> 11) & 1;
		cpu.iflag = (fl >> 9) & 1;
		/*
		 * The frame holds a *segment offset* in real mode and a linear
		 * address in protected/long mode. set_eip_linear() subtracts the
		 * current CS base, so the real-mode case has to add the base the
		 * restored selector will have: 16 * selector.
		 */
		if (!cpu.pm && !cpu.lm) {
			g_sregs.cs.selector = cs;
			g_sregs.cs.base = (uint64_t)cs * 16u;
			set_eip_linear((uint32_t)ip);
		} else {
			g_sregs.cs.selector = cs;
			set_eip_linear(ip);
		}
		return STEP_CONTINUE;
	}

	case 0x50: case 0x51: case 0x52: case 0x53:
	case 0x54: case 0x55: case 0x56: case 0x57:
	case 0x58: case 0x59: case 0x5A: case 0x5B:
	case 0x5C: case 0x5D: case 0x5E: case 0x5F:
		/* push/pop r32, all eight registers and both modes. A routine saves
		 * whatever it clobbers, and in real mode the shim keeps a 32-bit
		 * stack anyway (push32/pop32), so the width does not depend on the
		 * mode here -- only the register number does. */
		/*
		 * In 16-bit code these are two-byte pushes and pops. Pushing
		 * four bytes there leaves the stack pointer two bytes below
		 * where the guest's own `ret`/`iret` expects to find the frame,
		 * and the interrupt stub that saves AX with `push %ax` is the
		 * most common place it happens.
		 */
		if (!cpu.pm && !cpu.lm && !g_opsize16) {
			if (op < 0x58) {
				uint16_t sp = (uint16_t)((cpu.gpr[R_SP] & 0xFFFFu) - 2u);

				cpu.gpr[R_SP] = (cpu.gpr[R_SP] & 0xFFFF0000u) | sp;
				host_wr16(sp, (uint16_t)cpu.gpr[op - 0x50]);
			} else {
				uint16_t sp = (uint16_t)(cpu.gpr[R_SP] & 0xFFFFu);
				uint16_t v = host_rd16(sp);

				cpu.gpr[R_SP] = (cpu.gpr[R_SP] & 0xFFFF0000u) |
						(uint16_t)(sp + 2u);
				cpu.gpr[op - 0x58] = (cpu.gpr[op - 0x58] & 0xFFFF0000u) | v;
			}
			advance(1);
			return STEP_CONTINUE;
		}
		if (op < 0x58)
			push32(cpu.gpr[op - 0x50]);
		else
			cpu.gpr[op - 0x58] = pop32();
		advance(1);
		return STEP_CONTINUE;

	case 0xE8: { /* call rel16 / call rel32. The immediate width is the
		     * operand size, not the mode: a 16-bit code section emits a
		     * bare E8 rel16 even though the assembler's default in 32-bit
		     * code is rel32, and 0x66 flips it. A boot sector that
		     * factors its serial writer into a subroutine is the normal
		     * case, so real mode needs this too. */
		int width16 = (!cpu.pm && !g_opsize16) ||
			      (cpu.pm && g_opsize16);
		int32_t rel;

		g_opsize16 = 0;
		/* Both the return address and the branch target are *linear*:
		 * firmware runs with CS.base = 0xFFFF0000, so an EIP-relative
		 * target lands 4 GiB below the instruction. push32()/pop32()
		 * model a flat stack, so the pushed return address has to be
		 * the linear one for `ret` to find it. */
		if (width16) {
			uint64_t lin = at();

			rel = (int32_t)(int16_t)rd16(lin + 1);
			/*
			 * A 16-bit call pushes two bytes, so `ret` -- which pops
			 * a word in 16-bit code -- finds the return address.
			 * push32() here left two extra bytes between the return
			 * address and the caller's frame.
			 */
			if (!cpu.pm && !cpu.lm) {
				uint16_t sp = (uint16_t)((cpu.gpr[R_SP] & 0xFFFFu) - 2u);

				cpu.gpr[R_SP] =
					(cpu.gpr[R_SP] & 0xFFFF0000u) | sp;
				host_wr16(sp, (uint16_t)(lin + 3 - g_sregs.cs.base));
			} else {
				push32(lin + 3);
			}
			set_eip_linear(lin + 3 + (int64_t)rel);
			return STEP_CONTINUE;
		}
		{
			uint64_t lin = at();

			rel = (int32_t)host_rd32(lin + 1);
			/*
			 * The return address is pushed at the operand size of
			 * the *caller*: eight bytes in long mode, four in the
			 * 32-bit path. push32() knows which file to use but not
			 * how wide the caller's stack slot is, so long mode
			 * pushes here rather than through it.
			 */
			if (cpu.lm) {
				LM_R_PRE(R_SP) -= 8;
				lm_wr(LM_R_PRE(R_SP), lin + 5, 8);
			} else {
				push32(lin + 5);
			}
			set_eip_linear(lin + 5 + (int64_t)rel);
		}
		return STEP_CONTINUE;
	}

	case 0x39: { /* cmp r/m32, r32 */
		uint8_t modrm = mem_rd((uint32_t)(at() + 1));
		uint32_t addr, val;
		int reg, len;

		if ((modrm & 0xC0) == 0xC0) {
			cpu_cmp(cpu.gpr[modrm & 7], cpu.gpr[(modrm >> 3) & 7]);
			advance(2);
			return STEP_CONTINUE;
		}
		if (decode_mem_operand(at(), &addr, &reg, &len) < 0)
			return STEP_INVALID;
		if (!in_ram(addr, 4)) {
			/* Comparing against a device register would need a read
			 * exit whose result feeds a flag, not a register. No
			 * payload does that; say so instead of guessing. */
			return STEP_INVALID;
		}
		val = load32(addr);
		cpu_cmp(val, cpu.gpr[reg]);
		advance(len);
		return STEP_CONTINUE;
	}

	case 0x3B: { /* cmp r32, r/m32 */
		uint8_t modrm = mem_rd((uint32_t)(at() + 1));
		uint32_t addr, val;
		int reg, len;

		if ((modrm & 0xC0) == 0xC0) {
			cpu_cmp(cpu.gpr[(modrm >> 3) & 7], cpu.gpr[modrm & 7]);
			advance(2);
			return STEP_CONTINUE;
		}
		if (decode_mem_operand(at(), &addr, &reg, &len) < 0)
			return STEP_INVALID;
		if (!in_ram(addr, 4))
			return STEP_INVALID;
		val = load32(addr);
		cpu_cmp(cpu.gpr[reg], val);
		advance(len);
		return STEP_CONTINUE;
	}

	case 0x89: { /* mov r/m32/r/m16, r32/r16 */
		uint8_t modrm = mem_rd((uint32_t)(at() + 1));
		uint32_t src = cpu.gpr[(modrm >> 3) & 7];
		uint32_t addr;
		int reg, len, width = g_opsize16 ? 2 : 4;

		if ((modrm & 0xC0) == 0xC0) {        /* register form */
			if (width == 2)
				cpu.gpr[modrm & 7] =
					(cpu.gpr[modrm & 7] & 0xFFFF0000u) |
					(uint16_t)src;
			else
				cpu.gpr[modrm & 7] = src;
			advance(2);
			g_opsize16 = 0;
			return STEP_CONTINUE;
		}
		if (decode_mem_operand(at(), &addr, &reg, &len) < 0)
			return STEP_INVALID;
		g_opsize16 = 0;
		if (!in_ram(addr, (unsigned)width)) {   /* device register */
			g_mmio_addr = addr;
			g_mmio_len = width;
			g_mmio_reg_src = (modrm >> 3) & 7;
			advance(len);
			return STEP_MMIO_WRITE;
		}
		if (width == 2)
			host_wr16(addr, (uint16_t)src);
		else
			host_wr32(addr, src);
		advance(len);
		return STEP_CONTINUE;
	}

	case 0x85: { /* test r/m32, r32 */
		uint8_t modrm = mem_rd((uint32_t)(at() + 1));
		uint32_t v;

		/*
		 * The memory form is what a driver uses to test a device's status
		 * word in place -- `test DWORD PTR [ebx+0x2018], edx` -- so it is
		 * not an optional extra: refusing it made the boot payload an
		 * "unsupported opcode" the first time it peeked at a register
		 * block instead of a register.
		 */
		if ((modrm & 0xC0) != 0xC0) {
			uint32_t addr;
			int reg, len;

			if (decode_mem_operand(at(), &addr, &reg, &len) < 0)
				return STEP_INVALID;
			if (!in_ram(addr, 4))
				return STEP_INVALID;
			v = load32(addr) & cpu.gpr[reg];
			advance(len);
		} else {
			v = cpu.gpr[modrm & 7] & cpu.gpr[(modrm >> 3) & 7];
			advance(2);
		}
		cpu.zf = (v == 0);
		cpu.cf = 0;
		cpu.sf = ((v & 0x80000000u) != 0);
		return STEP_CONTINUE;
	}

	case 0x81: { /* group 1, imm32: cmp/add/sub/and/or r/m32, imm32 */
		uint8_t modrm = mem_rd((uint32_t)(at() + 1));
		int ext = (modrm >> 3) & 7;
		uint32_t imm;

		if ((modrm & 0xC0) != 0xC0) {
			/* Memory destination: the immediate follows the
			 * displacement, so it has to be decoded first. */
			uint32_t addr;
			/*
			 * opsize32(), not "g_opsize16 means 32-bit": this decoder
			 * also runs 16-bit real-mode code, where 0x66 flips the
			 * default *up* to 32 bits. Reading g_opsize16 raw here
			 * made `67 66 81 7d 00 58 53 44 54` (cmpl $imm32,
			 * (%ebp)) a 16-bit compare, so a guest that had followed
			 * the XSDT correctly failed its own signature test and
			 * reported no MADT.
			 */
			int reg, len, width = opsize32() ? 4 : 2;

			if (decode_mem_operand(at(), &addr, &reg, &len) < 0)
				return STEP_INVALID;
			imm = (width == 2)
				? imm16_at((uint32_t)(at() + len))
				: host_rd32(g_region_gpa +
					    (uint32_t)(cpu.eip + len));
			g_opsize16 = 0;
			if (!in_ram(addr, (unsigned)width))
				return STEP_INVALID;
			{
				uint32_t v = (width == 2) ? host_rd16(addr)
							  : host_rd32(addr);

				switch (ext) {
				case 7: cpu_cmp(v, imm); break;
				case 0: v += imm; break;
				case 1: v |= imm; break;
				case 4: v &= imm; break;
				case 5: v -= imm; break;
				default: return STEP_INVALID;
				}
				if (ext != 7) {
					if (width == 2)
						host_wr16(addr, (uint16_t)v);
					else
						host_wr32(addr, v);
				}
			}
			if (getenv("FAKEKVM_TRACE_MEM"))
				fprintf(stderr, "grp81: addr=%08x width=%d "
					"imm=%08x ext=%d next=%08x\n", addr, width,
					imm, ext,
					(unsigned)(cpu.eip + len + width));
			advance(len + width);
			return STEP_CONTINUE;
		}
		imm = host_rd32((uint32_t)(at() + 2));
		int reg = modrm & 7;

		switch (ext) {
		case 7: cpu_cmp(cpu.gpr[reg], imm); break;   /* cmp */
		case 0: cpu.gpr[reg] += imm; break;           /* add */
		case 1: cpu.gpr[reg] |= imm; break;           /* or  */
		case 4: cpu.gpr[reg] &= imm; break;           /* and */
		case 5: cpu.gpr[reg] -= imm; break;           /* sub */
		default: return STEP_INVALID;
		}
		advance(6);
		return STEP_CONTINUE;
	}

	case 0x8D: { /* lea r32, m */
		uint8_t modrm = mem_rd((uint32_t)(at() + 1));
		uint32_t addr;
		int reg, len;

		if ((modrm & 0xC7) == 0x04 &&
		    mem_rd((uint32_t)(at() + 2)) == 0x25) { /* [disp32] SIB */
			cpu.gpr[(modrm >> 3) & 7] =
				host_rd32((uint32_t)(at() + 3));
			advance(7);
			return STEP_CONTINUE;
		}
		/* [reg+disp8] / [reg+disp32]: the usual `lea 1(%ebx), %eax`. The
		 * decode already yields the address; no memory is touched. */
		if (decode_mem_operand(at(), &addr, &reg, &len) < 0)
			return STEP_INVALID;
		cpu.gpr[reg] = addr;
		advance(len);
		return STEP_CONTINUE;
	}

	case 0xFF: { /* group 5: jmp r/m32 */
		uint8_t modrm = mem_rd((uint32_t)(at() + 1));
		uint32_t addr;
		int reg, len;

		if (((modrm >> 3) & 7) != 4)
			return STEP_INVALID;
		if ((modrm & 0xC0) == 0xC0) {
			set_eip_linear(cpu.gpr[modrm & 7]);
			return STEP_CONTINUE;
		}
		if (decode_mem_operand(at(), &addr, &reg, &len) < 0)
			return STEP_INVALID;
		set_eip_linear(host_rd32(addr));   /* the pointer lives in RAM */
		return STEP_CONTINUE;
	}

	case 0x40: case 0x41: case 0x42: case 0x43: /* inc r32 */
	case 0x44: case 0x45: case 0x46: case 0x47: {
		/*
		 * Valid in real mode too, and there it is the 16-bit register
		 * unless a 66 prefix was seen -- the symmetric case of the
		 * dec r16/r32 handling below. Rejecting real mode made the
		 * `incl %ecx` at the bottom of an OS-style byte-summing loop
		 * an "unsupported opcode": the guest found the RSDP, entered
		 * the checksum walk and stopped.
		 */
		int r = op - 0x40;

		if (!cpu.pm && !opsize32()) {
			uint16_t v = (uint16_t)((cpu.gpr[r] & 0xFFFFu) + 1u);

			cpu.gpr[r] = (cpu.gpr[r] & 0xFFFF0000u) | v;
			cpu.zf = (v == 0);
			advance(1);
			return STEP_CONTINUE;
		}
		if (!cpu.pm)
			g_opsize16 = 0;
		cpu.gpr[r]++;
		cpu.zf = (cpu.gpr[r] == 0);   /* `inc ecx; jnz` style loops */
		advance(1);
		return STEP_CONTINUE;
	}
	case 0x48: case 0x49: case 0x4A: case 0x4B: /* dec r32 */
	case 0x4C: case 0x4D: case 0x4E: case 0x4F:
		/*
		 * Valid in real mode too. In 16-bit code the register is the
		 * 16-bit one, and the flag update is on the 16-bit result --
		 * which matters because the idiom this serves is a countdown
		 * loop that must stop when the low 16 bits reach zero. Rejecting
		 * real mode here made every `dec ax; jnz` loop in a boot-sector
		 * guest an "unsupported opcode"; masking only the low half does
		 * not work either, because an instruction that appears to change
		 * nothing leaves the loop running forever.
		 */
		if (!cpu.pm) {
			uint16_t v = (uint16_t)((cpu.gpr[op - 0x48] & 0xFFFFu) - 1u);

			cpu.gpr[op - 0x48] =
				(cpu.gpr[op - 0x48] & 0xFFFF0000u) | v;
			cpu.zf = (v == 0);
			advance(1);
			return STEP_CONTINUE;
		}
		cpu.gpr[op - 0x48]--;
		cpu.zf = (cpu.gpr[op - 0x48] == 0);  /* the key poll loop's exit */
		advance(1);
		return STEP_CONTINUE;

	case 0x80: { /* group 1, imm8, byte operand */
		uint8_t modrm = mem_rd((uint32_t)(at() + 1));
		int ext = (modrm >> 3) & 7;
		uint32_t addr;
		int reg, len;
		uint8_t imm, v;

		if (ext != 7)   /* only comparisons appear in our guests */
			return STEP_INVALID;
		if ((modrm & 0xC0) == 0xC0) {
			imm = mem_rd((uint32_t)(at() + 2));
			cpu_cmp(cpu.gpr[modrm & 7] & 0xFF, imm);
			advance(3);
			return STEP_CONTINUE;
		}
		if (decode_mem_operand(at(), &addr, &reg, &len) < 0)
			return STEP_INVALID;
		imm = mem_rd((uint32_t)(at() + len));
		if (!in_ram(addr, 1))
			return STEP_INVALID;
		v = host_byte(addr);
		cpu_cmp(v, imm);
		advance(len + 1);
		return STEP_CONTINUE;
	}

	/*
	 * F7 -- group 3: test / not / neg / mul.
	 *
	 * /0 is `test r/m32, imm32`, and OVMF runs exactly that -- `test ecx,
	 * 0x80000000` -- on the CPUID feature word, before the branch that
	 * decides whether the extended leaves exist. Without /0 the firmware
	 * stops between CPUID and its own answer, so a CPUID that works
	 * perfectly looks like one that never ran.
	 */
	case 0xF7: {
		uint8_t modrm = mem_rd((uint32_t)(at() + 1));
		uint32_t *dst = &cpu.gpr[modrm & 7];

		if ((modrm & 0xC0) != 0xC0)
			return STEP_INVALID;
		switch ((modrm >> 3) & 7) {
		case 0: {                               /* test r/m32, imm32 */
			uint32_t r = *dst & host_rd32(g_region_gpa +
						      (uint32_t)(at() + 2));

			cpu.zf = (r == 0);
			cpu.cf = 0;
			cpu.sf = (int)((r & 0x80000000u) != 0);
			advance(6);
			return STEP_CONTINUE;
		}
		case 2: *dst = ~*dst; break;            /* not */
		case 3: *dst = (uint32_t)(-(int32_t)*dst); break; /* neg */
		default: return STEP_INVALID;
		}
		advance(2);
		return STEP_CONTINUE;
	}

	case 0xC6: { /* mov r/m8, imm8 */
		uint8_t modrm = mem_rd((uint32_t)(at() + 1));
		uint32_t addr;
		int reg, len;
		uint8_t imm;

		if ((modrm & 0xC0) == 0xC0) {
			imm = mem_rd((uint32_t)(at() + 2));
			cpu.gpr[modrm & 7] = (cpu.gpr[modrm & 7] & 0xFFFFFF00u) |
					     imm;
			advance(3);
			return STEP_CONTINUE;
		}
		if (decode_mem_operand(at(), &addr, &reg, &len) < 0)
			return STEP_INVALID;
		imm = mem_rd((uint32_t)(at() + len));
		if (!in_ram(addr, 1)) {
			g_mmio_addr = addr;
			g_mmio_len = 1;
			g_mmio_reg_src = -1;
			advance(len + 1);
			/* The immediate is the value: splice it into EAX, which
			 * is what the exit path publishes as the written data. */
			cpu.gpr[R_AX] = imm;
			return STEP_MMIO_WRITE;
		}
		host_wr8(addr, imm);
		advance(len + 1);
		return STEP_CONTINUE;
	}

	case 0xC7: { /* mov r/m32/r/m16, imm32/imm16 */
		uint8_t modrm = mem_rd((uint32_t)(at() + 1));
		uint32_t addr;
		int reg, len, width = g_opsize16 ? 2 : 4;
		uint32_t imm;

		if ((modrm & 0xC0) == 0xC0) {
			if (width == 2) {
				cpu.gpr[modrm & 7] =
					(cpu.gpr[modrm & 7] & 0xFFFF0000u) |
					imm16_at((uint32_t)(at() + 2));
				advance(4);
			} else {
				cpu.gpr[modrm & 7] = host_rd32((uint32_t)(at() + 2));
				advance(6);
			}
			g_opsize16 = 0;
			return STEP_CONTINUE;
		}
		if (decode_mem_operand(at(), &addr, &reg, &len) < 0)
			return STEP_INVALID;
		g_opsize16 = 0;
		imm = (width == 2) ? imm16_at((uint32_t)(at() + len))
				   : host_rd32(g_region_gpa +
					       (uint32_t)(cpu.eip + len));
		if (!in_ram(addr, (unsigned)width)) {
			g_mmio_addr = addr;
			g_mmio_len = width;
			g_mmio_reg_src = -1;
			cpu.gpr[R_AX] = imm;    /* the exit publishes EAX */
			advance(len + width);
			return STEP_MMIO_WRITE;
		}
		if (width == 2)
			host_wr16(addr, (uint16_t)imm);
		else
			host_wr32(addr, imm);
		advance(len + width);
		return STEP_CONTINUE;
	}

	case 0xC3: /* ret: both modes, for the same reason as call/push/pop */
		/*
		 * In 16-bit code the return address is two bytes. Popping four
		 * leaves SP two bytes low for every return, so a helper called
		 * from a boot-sector guest corrupts the caller's stack a little
		 * more with each call -- and the symptom is not "the stack is
		 * wrong", it is a loop running its body twice because the
		 * instruction after the call is reached with a stray word on top.
		 */
		if (!cpu.pm && !cpu.lm && !g_opsize16) {
			uint16_t sp = (uint16_t)(cpu.gpr[R_SP] & 0xFFFFu);
			uint16_t t = host_rd16(sp);

			cpu.gpr[R_SP] = (cpu.gpr[R_SP] & 0xFFFF0000u) |
					(uint16_t)(sp + 2u);
			set_eip_linear((uint32_t)g_sregs.cs.base + t);
			return STEP_CONTINUE;
		}
		set_eip_linear(pop32());
		return STEP_CONTINUE;

	case 0x3A: { /* cmp r8, r/m8 -- the shim's compare ladder so far only
		     * had the 32-bit forms, and a byte comparison against a
		     * table is how a payload tests a struct field by field */
		uint8_t modrm = mem_rd((uint32_t)(at() + 1));
		int reg = (modrm >> 3) & 7;
		int len = 2;            /* opcode + register-form ModRM */
		uint32_t addr = 0;
		uint32_t rhs;

		if ((modrm & 0xC0) == 0xC0) {
			rhs = get_r8(modrm & 7);
		} else {
			/* decode_mem_operand() reports the operand length the same
			 * way every other memory-form handler here uses it. */
			if (decode_mem_operand(at(), &addr, &reg, &len) < 0)
				return STEP_INVALID;
			rhs = mem_rd(addr);
			reg = (modrm >> 3) & 7;
		}
		cpu_cmp(get_r8(reg), rhs);
		/* decode_mem_operand() counts the ModRM byte in `len` (every other
		 * memory-form handler here advances by exactly `len`). */
		advance(len);
		return STEP_CONTINUE;
	}

	case 0xEE: /* out dx, al */
	case 0xEF: /* out dx, eax */
		g_io_width = (op == 0xEF) ? (g_opsize16 ? 2 : 4) : 1;
		g_io_port = (uint16_t)(cpu.gpr[R_DX] & 0xFFFF);
		advance(1);
		return STEP_IO_OUT;

	case 0xE6: /* out imm8, al */
	case 0xE7: /* out imm8, eax */
		g_io_width = (op == 0xE7) ? (g_opsize16 ? 2 : 4) : 1;
		/*
		 * Record the port in g_io_port as well as in DX.
		 *
		 * `out imm8` has no DX operand, so a handler that only wrote DX
		 * left g_io_port holding whatever the previous DT instruction
		 * used. Everything downstream -- raise_io_exit(), and the VMM's
		 * own device lookup -- reads g_io_port, so the access was
		 * attributed to the wrong port: the guest wrote 0x21 and the
		 * VMM was told 0x64. Copying the immediate into DX keeps the
		 * register file looking like a real CPU's would, but the port
		 * still has to be recorded separately.
		 */
		cpu.gpr[R_DX] = mem_rd((uint32_t)(at() + 1));
		g_io_port = (uint16_t)(cpu.gpr[R_DX] & 0xFFFF);
		advance(2);
		return STEP_IO_OUT;

	case 0xE4: /* in al, imm8 */
	case 0xE5: /* in eax, imm8 */
		g_io_width = (op == 0xE5) ? (g_opsize16 ? 2 : 4) : 1;
		g_io_in_target = R_AX;
		cpu.gpr[R_DX] = mem_rd((uint32_t)(at() + 1));
		g_io_port = (uint16_t)(cpu.gpr[R_DX] & 0xFFFF);
		advance(2);
		return STEP_IO_IN;

	case 0xEC: /* in al, dx */
	case 0xED: /* in eax, dx */
		g_io_width = (op == 0xED) ? (g_opsize16 ? 2 : 4) : 1;
		g_io_in_target = R_AX;
		g_io_port = (uint16_t)(cpu.gpr[R_DX] & 0xFFFF);
		advance(1);
		return STEP_IO_IN;

	case 0xE9: { /* jmp rel16 / jmp rel32 -- same operand-size rule as E8.
		* The reset vector is 16-bit code, and its last instruction is
		* `E9 rel16` ("jmp far", the classic five-instruction form is
		* EB FD; OVMF uses E9 with a 16-bit displacement). Decoding it
		* as rel32 reads four bytes where three belong: the branch lands
		* 64 KiB past its target, somewhere above 4 GiB, and the firmware
		* executes zeroes. That was the 0x10090fef2 fetch. */
		uint64_t lin = at();
		int width16 = (!cpu.pm && !g_opsize16) ||
			      (cpu.pm && g_opsize16);

		if (width16) {
			int32_t rel = (int32_t)(int16_t)host_rd16(lin + 1);

			set_eip_linear(lin + 3 + (int64_t)rel);
			return STEP_CONTINUE;
		} else {
			int32_t rel = (int32_t)host_rd32(lin + 1);

			set_eip_linear(lin + 5 + (int64_t)rel);
			return STEP_CONTINUE;
		}
	}

	case 0x08: case 0x00: /* or / add r/m8, r8 -- the byte form, which is
		     * the only shape these opcodes have with a byte ModRM */
	case 0x01: case 0x09: case 0x21: case 0x29: {
		/* add / or / and / sub r/m32, r32 */
		uint8_t modrm = mem_rd((uint32_t)(at() + 1));
		int reg = (modrm >> 3) & 7;
		int rm = modrm & 7;
		uint32_t *dst;

		if ((modrm & 0xC0) != 0xC0)
			return STEP_INVALID;   /* memory forms: not needed yet */
		if (op == 0x08 || op == 0x00) {
			/* Byte form: 08 /r is `or r/m8, r8`, and the general
			 * handlers in this switch are the 32-bit opcodes 09 and
			 * 01 with their low bit cleared. Decoding 08 as a 32-bit
			 * `or` would smear AL over the whole accumulator. */
			uint32_t v = get_r8(rm);

			if (op == 0x08)
				v |= get_r8(reg);
			else
				v += get_r8(reg);
			set_r8(rm, v);
			advance(2);
			return STEP_CONTINUE;
		}
		dst = &cpu.gpr[rm];
		switch (op) {
		case 0x01: *dst += cpu.gpr[reg]; break;
		case 0x09: *dst |= cpu.gpr[reg]; break;
		case 0x21: *dst &= cpu.gpr[reg]; break;
		case 0x29: *dst -= cpu.gpr[reg]; break;
		}
		advance(2);
		return STEP_CONTINUE;
	}

	case 0xC1: { /* group 2, imm8: rol/ror/shl/shr/sar r32, imm8 */
		uint8_t modrm = mem_rd((uint32_t)(at() + 1));
		uint8_t imm = mem_rd((uint32_t)(at() + 2));
		uint32_t *dst = &cpu.gpr[modrm & 7];

		if ((modrm & 0xC0) != 0xC0)
			return STEP_INVALID;
		switch ((modrm >> 3) & 7) {
		case 0: { /* rol */
			unsigned n = imm & 31;

			*dst = n ? (*dst << n) | (*dst >> (32 - n)) : *dst;
			break;
		}
		case 1: { /* ror */
			unsigned n = imm & 31;

			*dst = n ? (*dst >> n) | (*dst << (32 - n)) : *dst;
			break;
		}
		case 4: *dst = (imm >= 32) ? 0 : (*dst << imm); break;
		case 5: *dst = (imm >= 32) ? 0 : (*dst >> imm); break;
		case 7: *dst = (uint32_t)((int32_t)*dst >> (imm & 31)); break;
		default: return STEP_INVALID;
		}
		/*
		 * ZF follows the result for shl/shr/sar (not for rotates, where it
		 * is architecturally undefined). Leaving it stale made
		 * `shr ecx, 3; jz no_madt` decide on whatever the *previous*
		 * comparison had left behind: the guest computed a correct
		 * XSDT entry count of 3, then jumped to "no MADT" anyway.
		 */
		if (((modrm >> 3) & 7) >= 4)
			cpu.zf = (*dst == 0);
		advance(3);
		return STEP_CONTINUE;
	}

	case 0xA5: { /* movsd: copy 4 bytes, ESI -> EDI */
		uint32_t v;

		if (!in_ram(cpu.gpr[R_SI], 4) || !in_ram(cpu.gpr[R_DI], 4))
			return STEP_INVALID;
		v = host_rd32(cpu.gpr[R_SI]);
		host_wr32(cpu.gpr[R_DI], v);
		cpu.gpr[R_SI] += 4;
		cpu.gpr[R_DI] += 4;
		advance(1);
		return STEP_CONTINUE;
	}

	case 0xAB: /* stosd: EAX -> [EDI], EDI += 4 */
		host_wr32(cpu.gpr[R_DI], cpu.gpr[R_AX]);
		cpu.gpr[R_DI] += 4;
		advance(1);
		return STEP_CONTINUE;

	case 0xF4: /* hlt */
		/*
		 * HLT is a one-byte instruction and the interrupt return address
		 * is the instruction after it (Intel SDM: on a wake-up from HLT
		 * the saved RIP is the following instruction), so advancing here
		 * is right and `iret` resumes at `dec`/`jmp` rather than
		 * re-executing the halt.
		 */
		advance(1);
		return STEP_HLT;

	default:
		return STEP_INVALID;
	}
}

static void raise_io_exit(int is_in, int width, uint32_t value)
{
	size_t off = offsetof(struct kvm_run, io) + sizeof(g_run->io);
	uint8_t *data = (uint8_t *)g_run + off;
	int i;

	g_run->exit_reason = KVM_EXIT_IO;
	g_run->io.direction = is_in ? KVM_EXIT_IO_IN : KVM_EXIT_IO_OUT;
	g_run->io.size = (__u8)width;
	/*
	 * Port from the register file the decoder used, or from g_io_port when
	 * it set that instead.
	 *
	 * DX is where a real CPU keeps the port for `out dx, al` and where
	 * `out imm8` copies its immediate, so it is right for both. The
	 * long-mode decoder keeps its own copy (lm_io_is_64bit), which is why the
	 * first read has to pick the array rather than cpu.gpr[] unconditionally.
	 * g_io_port is the fallback for the paths that record it directly and
	 * leave DX alone.
	 */
	/*
	 * The port is what the decoder recorded.
	 *
	 * g_io_port is set by every I/O decode path -- the 16-bit one, the
	 * 32-bit one and the long-mode one each assign it, and `out imm8` copies
	 * its immediate there as well as into DX. Reading DX instead is wrong
	 * for `test al,2` (A8), which raises no exit but left a stale DX behind:
	 * the *previous* port then got reported again, which is how one `out 0xE9`
	 * came to be delivered three times.
	 */
	g_run->io.port = g_io_port;
	g_run->io.count = 1;
	g_run->io.data_offset = (__u8)off;
	if (!is_in)
		for (i = 0; i < width; i++)
			data[i] = (uint8_t)(value >> (8 * i));
}

static void raise_mmio_exit(int is_write, uint64_t addr, int len,
			    uint32_t value)
{
	int i;

	g_run->exit_reason = KVM_EXIT_MMIO;
	g_run->mmio.phys_addr = addr;
	g_run->mmio.len = (__u8)len;
	g_run->mmio.is_write = (__u8)(is_write ? 1 : 0);
	memset(g_run->mmio.data, 0, sizeof(g_run->mmio.data));
	if (is_write)
		for (i = 0; i < len; i++)
			g_run->mmio.data[i] = (uint8_t)(value >> (8 * i));
}

/*
 * Interrupt delivery.
 *
 * A real CPU, with IF set and a PIT tick pending, pushes a frame and jumps
 * through the IDT gate before executing the next instruction. Emulating that
 * is what lets a guest poll a tick counter that only an interrupt handler
 * updates -- OVMF's timer library, and everything built on it.
 *
 * The frame is the long-mode one, pushed in hardware order:
 *
 *   [rsp-8]  SS        (only on a privilege change)
 *   [rsp-16] RSP       (only on a privilege change)
 *   [rsp-24] RFLAGS
 *   [rsp-32] CS
 *   [rsp-40] RIP
 *
 * Everything here runs at ring 0 with no TSS, so the short form is used, and
 * iretq pops exactly these three. The error-code slot is present for the
 * vectors that have one; IRQ0 does not, and pushing one anyway would put the
 * handler's stack off by eight bytes.
 *
 * Returns 1 if a frame was pushed and the guest is now in its handler.
 */
/*
 * Report the legacy IRQ counts at exit, when asked. Printed to stderr so it
 * cannot pollute the guest's stdout, which tests compare byte for byte.
 */
void fakekvm_report_irqs(void)
{
	int i;

	if (getenv("FAKEKVM_IRQ_REPORT") == NULL)
		return;
	fprintf(stderr, "fakekvm: irq raises:");
	for (i = 0; i < 32; i++)
		if (g_irq_raised[i] != 0)
			fprintf(stderr, " %d=%lu", i, g_irq_raised[i]);
	fprintf(stderr, "  eois=%lu\n", g_pic_eois);
}

/*
 * Master/slave 8259 interrupt mask registers, as a guest programs them.
 *
 * The shim raises lines but has no PIC, so without this a guest that unmasks
 * IRQ 1 in the real PIC and waits would still be told nothing arrived -- and,
 * worse, a guest that *masks* everything expects no interrupt, which a shim that
 * ignored the mask cannot honour. Only the mask register (port base+1) is
 * modelled: that is the one piece of PIC state an interrupt test observes.
 */
#define FAKE_PIC1_CMD  0x20
#define FAKE_PIC1_MASK 0x21
#define FAKE_PIC2_CMD  0xA0
#define FAKE_PIC2_MASK 0xA1

static uint8_t g_pic_mask1 = 0xFF;   /* everything masked, as after reset */
static uint8_t g_pic_mask2 = 0xFF;

static int pic_line_unmasked(unsigned irq)
{
	if (irq < 8)
		return (g_pic_mask1 & (1u << irq)) == 0;
	return (g_pic_mask2 & (1u << (irq - 8))) == 0;
}

/*
 * The in-service register.
 *
 * A real 8259 latches the line it delivered and refuses a second interrupt on
 * the same line until the handler writes the end-of-interrupt command. Without
 * that bit this shim delivered a nested interrupt on top of a running handler:
 * the second frame was pushed at the same gate, the guest read the second scan
 * code inside what it thought was one handler invocation, and its own `iret`
 * then unwound the wrong frame. A two-byte extended key (0xE0, then the code)
 * is exactly the sequence that triggers it, which is why every plain key worked
 * and no arrow key did.
 */
static int g_pic_in_service;    /* bit N set: IRQ N is being handled */
/*
 * The stack pointer captured when the current frame was pushed. A handler that
 * has not executed `iret` yet leaves SP below this value (the stack grows down),
 * and delivering another interrupt there nests inside the handler.
 */
static uint32_t g_frame_sp;
static unsigned g_pic_isr_irq;
/* Which lines are currently held high by their device. */
static unsigned g_pic_line_high;

static int pic_line_servicing(unsigned irq)
{
	return (g_pic_in_service & (1 << (irq & 7))) != 0;
}

static int deliver_irq(unsigned vec, uint64_t push_rflags)
{
	uint64_t rsp, gate;
	uint16_t cs;

	if (!g_idt_valid || !guest_has_gate(vec))
		return 0;
	gate = gate_offset(vec);
	/*
	 * The frame records the *interrupted* code's CS, not the gate's: `iret`
	 * returns to the selector that was running, which is what makes a
	 * handler able to return to its caller at all. Pushing the gate's
	 * selector (0x08 in every guest here) instead sent every return into the
	 * flat 16-bit descriptor at 0x08 -- and since set_eip_linear() subtracts
	 * the CS base, the guest resumed at an address that only looked right
	 * when the base happened to be the same.
	 */
	cs = g_sregs.cs.selector;
	/*
	 * The frame is the width of the *code* that was interrupted, not of the
	 * host. Three slots either way, but in 16-bit code each is a word: the
	 * handler ends with `iret`, which pops IP, CS and FLAGS as words, and a
	 * frame of three qwords makes it pop the high halves as the next
	 * instruction pointer. That is how an injected IRQ 1 returned to
	 * 0x00091dfa instead of to the halted guest.
	 */
	/*
	 * The interrupted code's CS is the selector the frame carries. In real
	 * mode deliver_irq() sets g_sregs.cs.selector and relies on set_eip_linear
	 * to apply it, but set_eip_linear() takes the base from the *current* CS
	 * (apply_cs_left) -- so setting the selector first is what makes the
	 * handler run at the right address. Without it the gate offset was
	 * interpreted in the caller's segment and the handler ran from 0008.
	 */
	if (!cpu.pm && !cpu.lm && !g_opsize16) {
		uint16_t sp = (uint16_t)((cpu.gpr[R_SP] & 0xFFFFu) - 6u);

		/* EIP is already an offset inside CS in real mode, so the return
		 * slot is cpu.eip itself -- not lin_at(), which would push the
		 * linear address. */
		host_wr16(sp, (uint16_t)cpu.eip);
		host_wr16((uint16_t)(sp + 2u), cs);
		host_wr16((uint16_t)(sp + 4u), (uint16_t)push_rflags);
		/*
		 * cpu.gpr[], not LM_R(): the long-mode register file (gpr64[]) and
		 * the 16/32-bit one (gpr[]) are separate, and a real-mode guest
		 * only ever writes the latter. Reading the stack pointer from the
		 * long-mode file here saw zero and pushed the interrupt frame to
		 * address 0xFFFFFFFA, so the handler ran on a stack that was not
		 * there.
		 */
		cpu.gpr[R_SP] = (cpu.gpr[R_SP] & 0xFFFF0000u) | sp;
	} else {
		rsp = (cpu.lm ? LM_R(R_SP) : (uint64_t)cpu.gpr[R_SP]) - 24;
		lm_wr(rsp + 0, lin_at(), 8);
		lm_wr(rsp + 8, cs, 8);
		lm_wr(rsp + 16, push_rflags, 8);
		if (cpu.lm)
			LM_R(R_SP) = rsp;
		else
			cpu.gpr[R_SP] = (uint32_t)rsp;
	}
	g_sregs.cs.selector = cs;
	set_eip_linear((uint32_t)gate);
	return 1;
}

static int fake_run(void)
{
	if (getenv("FAKEKVM_OPLOG"))
		fprintf(stderr, "oplog: enter eip=%08x pm=%d db=%d\n",
			(unsigned)cpu.eip, cpu.pm, cpu.db);
	if (!g_have_regs) {
		errno = EINVAL;
		return -1;
	}

	/* Pick up whatever the VMM answered the previous exit with. This is the
	 * moment the guest "sees" an IN or an MMIO read complete. */
	if (g_io_in_reg >= 0) {
		uint8_t *data = (uint8_t *)g_run + g_run->io.data_offset;
		uint32_t v = 0;
		int i;

		for (i = 0; i < g_io_width && i < 4; i++)
			v |= (uint32_t)data[i] << (8 * i);
		/*
		 * A 1-byte IN loads AL only. Writing the whole 32-bit GPR throws
		 * away the high half -- and a driver that keeps the character it
		 * is about to send in AH (`mov ah, al`, poll LSR in AL, then
		 * `mov al, ah`) sees its saved byte replaced by the LSR value.
		 */
		if (lm_io_is_64bit) {
			/* IN from 64-bit code: AL, AX or EAX of the 64-bit file,
			 * zero-extended exactly as the ISA does. */
			if (g_io_width == 1)
				LM_R(0) = (LM_R(0) & ~0xFFull) | (v & 0xFF);
			else if (g_io_width == 2)
				LM_R(0) = (LM_R(0) & ~0xFFFFull) | (v & 0xFFFF);
			else
				LM_R(0) = (LM_R(0) & ~0xFFFFFFFFull) |
					  (v & 0xFFFFFFFFull);
		} else if (g_io_width == 1) {
			set_r8(0, v);
		} else if (g_io_width == 2) {
			gpr_set16(0, (uint16_t)v);
		} else {
			cpu.gpr[g_io_in_reg] = v;
		}
		lm_io_is_64bit = 0;
		g_io_in_reg = -1;
	}
	if (g_mmio_reg >= 0) {
		uint32_t v = 0;
		int i;

		for (i = 0; i < g_mmio_len && i < 8; i++)
			v |= (uint32_t)g_run->mmio.data[i] << (8 * i);
		cpu.gpr[g_mmio_reg] = v;
		g_mmio_reg = -1;
	}

	unsigned long long watchdog = 0;
	static unsigned long long spin_total;
	/*
	 * A guest that waits for an interrupt spins forever here, because
	 * this shim has no way to deliver one: injection needs an IDT, an
	 * IRET to return through, and an IF flag, and none of the three are
	 * modelled. Detecting the spin and saying so turns an apparent hang
	 * into a reportable limit. FAKEKVM_SPIN_LIMIT=N changes the budget;
	 * 0 disables the check.
	 */
	unsigned long long spin_limit = 60000000ULL;
	{
		const char *w = getenv("FAKEKVM_WATCH");

		if (w != NULL) {
			g_watch_on = 1;
			g_watch_addr = strtoull(w, NULL, 0);
		}
	}
	const char *sl = getenv("FAKEKVM_SPIN_LIMIT");

	if (sl != NULL)
		spin_limit = strtoull(sl, NULL, 0);

	for (;;) {
		enum step_result r;

		/*
		 * Tick the PIT.
		 *
		 * The guest programs the PIT divisor itself; the shim does not
		 * read it back, because the only thing that matters here is
		 * that ticks arrive at a steady rate relative to instruction
		 * count. A period of 4096 instructions is fast enough that a
		 * polling loop sees the counter move quickly and slow enough
		 * that the handler's own cost does not dominate.
		 *
		 * Only delivered when IF is set: a guest that has done `cli`
		 * expects no interrupts, and delivering one anyway is the kind
		 * of inaccuracy that shows up as a mystery double fault.
		 */
		if (g_pit_created && cpu.lm && cpu.iflag &&
		    (++g_pit_count & 0xFFFu) == 0)
			deliver_irq(0, (uint64_t)g_pit_rflags);

		if (spin_limit != 0 && ++spin_total > spin_limit) {
			uint64_t pc = lin_at();

			fprintf(stderr,
				"fakekvm: stopping after %llu instructions in one "
				"KVM_RUN, at lin=0x%llx\n"
				"fakekvm: the guest is waiting for an interrupt, and "
				"this shim cannot inject one\n",
				spin_total, (unsigned long long)pc);

			g_run->exit_reason = KVM_EXIT_HLT;
			return 0;
		}
		if (getenv("FAKEKVM_WATCHDOG") && ++watchdog > 20000000ULL) {
			fprintf(stderr, "fakekvm: watchdog: stuck at eip=%08x "
				"ax=%08x avail=%04x used=%04x last_poll=%08x\n",
				(unsigned)cpu.eip, cpu.gpr[0] & 0xFFFF,
				host_rd16(0xDF002), host_rd16(0xDF042), 0u);
			g_run->exit_reason = KVM_EXIT_SHUTDOWN;
			return 0;
		}

		r = step();

		/* A pending 66 is consumed here, once, after the instruction that
		 * used it. Handlers that model the 16-bit width clear the flag
		 * themselves; the ones that do not (a jcc, a ret, a register-only
		 * form) would otherwise leak it into the next instruction, which
		 * is how a plain `81 3d imm32` came to be decoded as 16-bit. The
		 * three exit results are excluded because that instruction is not
		 * finished yet and is re-executed after the host services it. */
		if (g_opsize16 && !g_prefix16 && r != STEP_IO_IN &&
		    r != STEP_MMIO_READ && r != STEP_MMIO_WRITE)
			g_opsize16 = 0;

		if (r == STEP_CONTINUE)
			continue;

		if (r == STEP_IO_OUT) {
			/*
			 * Send only the bytes the instruction actually wrote. `outb`
			 * transfers AL, and passing the whole of EAX instead leaked the
			 * high half into three bytes the guest never sent -- which the
			 * debug console printed as a stray 0xFF before every line, and
			 * which no serial device model would catch because the port is
			 * write-only.
			 */
			uint32_t v = lm_io_is_64bit ? (uint32_t)LM_R(R_AX)
						    : cpu.gpr[R_AX];

			if (g_io_width == 1)
				v &= 0xFFu;
			else if (g_io_width == 2)
				v &= 0xFFFFu;
			/*
			 * The 8259 mask registers are absorbed here rather than
			 * forwarded. This shim has no PIC (KVM provides the real
			 * one on hardware), so a guest's `out 0x21` would reach
			 * the VMM's device table, find nothing, and be counted as
			 * an unhandled access -- and more to the point, the shim
			 * would keep delivering an interrupt the guest had just
			 * masked. Recording the mask is the smallest model that
			 * makes "the guest unmasked IRQ 1" observable and
			 * "the guest masked it" honoured.
			 */
			if (g_io_width == 1) {
				/*
				 * Use the port the decoder recorded, not DX: the
				 * 16-bit and long-mode paths each keep their own
				 * copy, and in the 16-bit path DX is not touched
				 * at all for `out imm8` -- reading it there gives
				 * whatever the last `mov %dx` left behind, which is
				 * how this absorption first failed to match 0x21
				 * and the mask write leaked through to the VMM.
				 */
				uint16_t port = g_io_port;

				if (port == FAKE_PIC1_MASK) {
					g_pic_mask1 = (uint8_t)v;
					lm_io_is_64bit = 0;
					continue;
				}
				if (port == FAKE_PIC2_MASK) {
					g_pic_mask2 = (uint8_t)v;
					lm_io_is_64bit = 0;
					continue;
				}
				/*
				 * End-of-interrupt. There is no in-service register
				 * here, so the write is absorbed and counted: a handler
				 * that acknowledges is what tells a test the interrupt
				 * path ran to completion, and leaving it to reach the
				 * VMM would report it as an unhandled access.
				 */
				if (port == FAKE_PIC1_CMD || port == FAKE_PIC2_CMD) {
					/*
					 * Only OCW2-shaped bytes are an
					 * end-of-interrupt. The PIC is
					 * initialised by writing ICW1
					 * (0x11: bit 4 set) to the same
					 * port, and counting that as an
					 * acknowledgement made a single
					 * keystroke look like two.
					 */
					if ((v & 0xE0u) != 0x20u) {
						lm_io_is_64bit = 0;
						continue;
					}
					g_pic_eois++;
					/* Any end-of-interrupt command releases
					 * the line that was in service. The exact
					 * encoding (specific/non-specific, rotate)
					 * does not change what this shim has to
					 * know: the handler is done. */
					g_pic_in_service = 0;
					g_pic_isr_irq = 0;
					lm_io_is_64bit = 0;
					continue;
				}
			}
			/* raise_io_exit() reads the flag to pick the register
			 * file for the *port*, so it is cleared after the call,
			 * not before. */
			raise_io_exit(0, g_io_width, v);
			lm_io_is_64bit = 0;
			return 0;
		}
		if (r == STEP_IO_IN) {
			/*
			 * Reading the 8259 mask registers is answered here, from
			 * the modelled mask, for the same reason the write is
			 * absorbed: there is no PIC in the shim, the VMM has no
			 * device at 0x21, and a guest that reads 0xFF back would
			 * think every line was masked and give up on the
			 * interrupt before it ever enabled it.
			 */
			if (g_io_width == 1 &&
			    (g_io_port == FAKE_PIC1_MASK ||
			     g_io_port == FAKE_PIC2_MASK)) {
				uint32_t v = (g_io_port == FAKE_PIC1_MASK)
					     ? g_pic_mask1 : g_pic_mask2;

				/*
				 * Written into the register file here, not
				 * staged for the next call: this answer comes
				 * from the shim itself, so there is no round
				 * trip through the VMM to wait for.
				 * g_io_in_reg stays -1 so the next fake_run()
				 * does not overwrite this with stale io.data.
				 */
				cpu.gpr[g_io_in_target] =
					(cpu.gpr[g_io_in_target] & 0xFFFFFF00u) |
					(v & 0xFFu);
				g_io_in_reg = -1;
				lm_io_is_64bit = 0;
				continue;
			}
			g_io_in_reg = g_io_in_target;
			raise_io_exit(1, g_io_width, 0);
			return 0;
		}
		if (r == STEP_MMIO_READ || r == STEP_MMIO_WRITE) {
			int is_write = (r == STEP_MMIO_WRITE);

			if (is_write)
				g_mmio_reg = -1;
			else
				g_mmio_reg = g_mmio_reg_src;
			raise_mmio_exit(is_write, g_mmio_addr, g_mmio_len,
					cpu.gpr[R_AX]);
			return 0;
		}
		if (r == STEP_HLT) {
			/*
			 * A halted guest is the idle point, and the only place a
			 * level-triggered interrupt may be delivered from.
			 *
			 * Delivering after every exit looks more faithful and is
			 * wrong here: an I/O exit resumes this loop inside the
			 * handler that caused it, so the next delivery landed
			 * before that handler's own `iret` -- the outer frame was
			 * abandoned and the guest resumed in the middle of its own
			 * epilogue. With IF set and HLT executed, the guest has
			 * explicitly said "I am idle, wake me"; anywhere else it is
			 * still busy.
			 *
			 * If a line is up and unmasked, deliver and continue --
			 * that is a wake-up, not a shutdown. Otherwise report the
			 * halt, because nothing is going to wake this guest.
			 */
			/*
			 * Wait until the handler that is already running has
			 * returned. SP above the frame it pushed means `iret`
			 * has run and the guest is back in the code it
			 * interrupted; anything else and a delivery here would
			 * nest a second frame inside the first handler, whose
			 * own `iret` then pops the wrong one.
			 */
			if (g_pic_in_service != 0 &&
			    (cpu.gpr[R_SP] & 0xFFFFu) <= g_frame_sp) {
				g_sregs.cs.l = cpu.lm;
				g_sregs.cs.db = cpu.db;
				g_run->exit_reason = KVM_EXIT_HLT;
				return 0;
			}
			if (cpu.iflag && g_pic_line_high != 0) {
				unsigned irq;
				int woke = 0;

				for (irq = 0; irq < 8; irq++) {
					unsigned bit = 1u << irq;

					if ((g_pic_line_high & bit) == 0)
						continue;
					if (!pic_line_unmasked(irq))
						continue;
					if (pic_line_servicing(irq))
						continue;
					if (!deliver_irq(0x20u + irq,
							 (uint64_t)g_pit_rflags))
						continue;
					g_pic_in_service |= (int)bit;
					g_pic_isr_irq = irq;
					if (irq == 1)
						g_kbd_irqs++;
					woke = 1;
					break;
				}
				if (woke)
					continue;
			}
			g_sregs.cs.l = cpu.lm;
			g_sregs.cs.db = cpu.db;
			g_run->exit_reason = KVM_EXIT_HLT;
			return 0;
		}
		if (r == STEP_FAULT) {
			/* Real KVM only reports a fault to userspace when it cannot
			 * inject it itself. FAKEKVM_INTERCEPT_FAULTS reproduces that
			 * case so the VMM's IDT decoding can be exercised. */
			if (getenv("FAKEKVM_INTERCEPT_FAULTS")) {
				g_run->exit_reason = KVM_EXIT_EXCEPTION;
				g_run->ex.exception = g_fault_vec;
				g_run->ex.error_code = 0;
				g_fault_vec = -1;
				return 0;
			}
			/* A real CPU transfers control to the IDT gate when one is
			 * present and triple-faults when there is none. We can do
			 * the transfer but not the exception frame, so guest
			 * handlers here must jump to a fixed continuation instead
			 * of using IRET (see the header comment). */
			if (!guest_has_gate((unsigned)g_fault_vec)) {
				fprintf(stderr,
					"fakekvm: fault #%d at %08x with no gate "
					"-> triple fault\n",
					g_fault_vec, (unsigned)cpu.eip);
				g_run->exit_reason = KVM_EXIT_SHUTDOWN;
				return 0;
			}
			{
				uint64_t off = gate_offset((unsigned)g_fault_vec);

				fprintf(stderr,
					"fakekvm: delivering #%d to 0x%llx "
					"(no exception frame pushed)\n",
					g_fault_vec,
					(unsigned long long)off);
				set_eip_linear((uint32_t)off);
				cpu.pm = 1;
				g_fault_vec = -1;
				continue;
			}
		}
		if (r == STEP_SHUTDOWN) {
			g_run->exit_reason = KVM_EXIT_SHUTDOWN;
			return 0;
		}

		{
			uint64_t at_lin = lin_at();
			int i;

			fprintf(stderr,
				"fakekvm: unsupported opcode 0x%02x at %04x:%08x "
				"(pm=%d db=%d lm=%d paging=%d)\n",
				mem_rd(at()), g_sregs.cs.selector,
				(uint32_t)cpu.eip, cpu.pm, cpu.db, cpu.lm, g_paging);
			/*
			 * The registers, the address and the surrounding bytes are
			 * what turn this from "something is wrong" into a fix. A
			 * decoder that stops without saying where it was has cost
			 * several sessions on this project already.
			 */
			fprintf(stderr,
				"  lin=%llx cr2=%llx\n"
				"  rax=%llx rbx=%llx rcx=%llx rdx=%llx\n"
				"  rsi=%llx rdi=%llx rsp=%llx rbp=%llx\n"
				"  bytes:",
				(unsigned long long)at_lin,
				(unsigned long long)g_sregs.cr2,
				(unsigned long long)cpu.gpr64[0],
				(unsigned long long)cpu.gpr64[3],
				(unsigned long long)cpu.gpr64[1],
				(unsigned long long)cpu.gpr64[2],
				(unsigned long long)cpu.gpr64[6],
				(unsigned long long)cpu.gpr64[7],
				(unsigned long long)cpu.gpr64[4],
				(unsigned long long)cpu.gpr64[5]);
			for (i = 0; i < 16; i++)
				fprintf(stderr, " %02x", host_byte(at_lin + (uint64_t)i));
			fprintf(stderr, "\n");
		}
		g_run->exit_reason = KVM_EXIT_SHUTDOWN;
		return 0;
	}
}

/* ================================================================ file hooks */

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

/* The VMM builds with -D_FILE_OFFSET_BITS=64, so its open() resolves to open64.
 * Both symbols must be interposed or the shim is silently bypassed. */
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

void *mmap64(void *addr, size_t len, int prot, int flags, int fd, off_t off)
{
	return fake_mmap(addr, len, prot, flags, fd, off);
}

/* ==================================================================== ioctl */

/*
 * CPUID. The VMM's model is: ask the kernel for its leaves, rewrite the
 * physical-address-width field of 0x80000008, then install the result. The shim
 * has to supply a plausible model or that path is never exercised; the values
 * below are the ones a 64-bit KVM guest needs to get past early boot (long mode,
 * TSC, APIC, no XSAVE-dependent state).
 */

static int fake_supported_cpuid(struct kvm_cpuid2 *cpuid)
{
	struct kvm_cpuid_entry2 *e;
	unsigned n;

	if (cpuid == NULL) {
		errno = EINVAL;
		return -1;
	}
	if (cpuid->nent < FAKE_CPUID_MAX) {
		cpuid->nent = FAKE_CPUID_MAX;
		errno = E2BIG;
		return -1;
	}

	n = 0;
	e = &cpuid->entries[n++];
	e->function = 0x00000000;
	e->eax = 0x0000000d;          /* max basic leaf            */
	e->ebx = 0x756e6547;          /* "Genu"                    */
	e->ecx = 0x6c65746e;          /* "ntel"                    */
	e->edx = 0x49656e69;          /* "ineI"                    */

	e = &cpuid->entries[n++];
	e->function = 0x00000001;
	e->eax = 0x000306f2;          /* family 6, model 6f        */
	e->ebx = 0x00000800;          /* 8 logical CPUs per package */
	e->ecx = 0x00000201;          /* SSE3, SSE4.1 fields only  */
	e->edx = 0x078bfbff;          /* FPU TSC MSR PAE CX8 APIC  */

	e = &cpuid->entries[n++];
	e->function = 0x00000007;
	e->index = 0;
	e->eax = 0x00000000;
	e->ebx = 0x00000000;
	e->ecx = 0x00000000;
	e->edx = 0x00000000;

	e = &cpuid->entries[n++];
	e->function = 0x0000000a;
	e->eax = 0x07300403;          /* architectural PMU         */

	e = &cpuid->entries[n++];
	e->function = 0x0000000b;
	e->index = 0;
	e->eax = 0x00000001;
	e->ebx = 0x00000002;
	e->ecx = 0x00000100;
	e->edx = 0x00000000;

	e = &cpuid->entries[n++];
	e->function = 0x0000000d;
	e->index = 0;
	e->eax = 0x00000007;
	e->ebx = 0x00000000;
	e->ecx = 0x00000000;
	e->edx = 0x00000000;

	e = &cpuid->entries[n++];
	e->function = 0x80000000;
	e->eax = 0x80000008;          /* max extended leaf         */

	e = &cpuid->entries[n++];
	e->function = 0x80000001;
	e->eax = 0x00000000;
	e->ebx = 0x00000000;
	e->ecx = 0x00000021;          /* LAHF/SAHF, LZCNT          */
	e->edx = 0x2c100800;          /* SYSCALL NX LM RDTSCP      */

	e = &cpuid->entries[n++];
	e->function = 0x80000008;
	e->eax = 0x00003028;          /* 40-bit phys, 48-bit virt  */
	e->ebx = 0x00000000;
	e->ecx = 0x00000000;
	e->edx = 0x00000000;

	cpuid->nent = n;

	/*
	 * Keep a copy for the CPUID instruction, so executing it in the
	 * interpreter gives the guest exactly what KVM advertises. A guest that
	 * sees "GenuineIntel" from one source and a different vendor (or no
	 * long-mode bit) from the other takes a different code path and the
	 * difference is invisible until much later.
	 */
	g_cpuid_nent = n < FAKE_CPUID_MAX ? n : FAKE_CPUID_MAX;
	memcpy(g_cpuid_entries, cpuid->entries,
	       g_cpuid_nent * sizeof(g_cpuid_entries[0]));
	return 0;
}

static int fake_set_cpuid2(struct kvm_cpuid2 *cpuid)
{
	unsigned i;

	if (cpuid == NULL) {
		errno = EINVAL;
		return -1;
	}
	/*
	 * Refuse what KVM would refuse: an empty or oversized model. The VMM must
	 * also have patched 0x80000008 to a width it actually maps, so record it
	 * for the trace -- a wrong value here is a guest that walks off the map.
	 */
	if (cpuid->nent == 0 || cpuid->nent > 128) {
		errno = EINVAL;
		return -1;
	}
	for (i = 0; i < cpuid->nent; i++) {
		if (cpuid->entries[i].function == 0x80000008) {
			g_cpuid_phys_bits = cpuid->entries[i].eax & 0xff;
			fprintf(stderr, "fakekvm: KVM_SET_CPUID2: phys addr width %u bits"
				" (%u leaves)\n", g_cpuid_phys_bits, cpuid->nent);
			break;
		}
	}
	/*
	 * Store the model this vCPU was actually given.
	 *
	 * The CPUID instruction must answer with exactly what the VMM set, not
	 * with what KVM_GET_SUPPORTED_CPUID advertised and not with zero. Not
	 * copying here is a shim that logs the model and then executes a
	 * different one: the guest sees every leaf unsupported, and a
	 * firmware that cannot identify its CPU takes paths for a machine
	 * without long mode. It looked exactly like a CPUID that was never
	 * configured, which sent me looking at the VMM's call site for far
	 * too long.
	 */
	g_cpuid_nent = cpuid->nent < FAKE_CPUID_MAX ? cpuid->nent
						  : FAKE_CPUID_MAX;
	memcpy(g_cpuid_entries, cpuid->entries,
	       g_cpuid_nent * sizeof(g_cpuid_entries[0]));
	return 0;
}

static int fake_ioctl(int fd, unsigned long req, void *arg)
{
	if (fd == FAKE_SYS_FD) {
		switch (req) {
		case KVM_GET_API_VERSION:
			return KVM_API_VERSION;
		case KVM_CREATE_VM:
			return FAKE_VM_FD;
		case KVM_GET_SUPPORTED_CPUID:
			return fake_supported_cpuid(arg);
		case KVM_CHECK_EXTENSION:
			/*
			 * Answer "yes" for the pieces the Linux boot path requires, so the
			 * VMM's own sequencing (capability probe, then the ioctl) is
			 * exercised instead of short-circuiting on the first probe. The
			 * shim cannot run 64-bit kernel code, so this only gets us as far
			 * as KVM_RUN -- which is the point: everything before it is ours.
			 */
			switch ((unsigned int)(uintptr_t)arg) {
			case KVM_CAP_IRQCHIP:
			case KVM_CAP_PIT2:
			case KVM_CAP_SET_IDENTITY_MAP_ADDR:
				return 1;
			default:
				return 0;
			}
		default:
			errno = ENOTTY;
			return -1;
		}
	}

	if (fd == FAKE_VM_FD) {
		switch (req) {
		case KVM_CREATE_IRQCHIP:
			/*
			 * Refuse after a vCPU exists, exactly as the kernel does.
			 *
			 * The shim has no PIC to create, so accepting unconditionally
			 * would be the easy thing and it would be a lie: an ordering
			 * bug that makes a real /dev/kvm fail with -EINVAL would pass
			 * here and then fail on hardware, which is the one failure mode
			 * a fake device must not have. This is not hypothetical -- the
			 * VMM called KVM_CREATE_IRQCHIP after KVM_CREATE_VCPU and
			 * nothing noticed until this check existed.
			 */
			if (g_vcpu_created) {
				errno = EINVAL;
				return -1;
			}
			g_irqchip_created = 1;
			/*
			 * Report the legacy IRQ counts when the process ends.
			 * Registered here rather than in a constructor because
			 * this is the first moment there can be anything to
			 * report, and atexit runs after the guest has finished
			 * with stderr.
			 */
			if (!g_irq_report_hooked) {
				g_irq_report_hooked = 1;
				atexit(fakekvm_report_irqs);
			}
			return 0;
		case KVM_CREATE_PIT2: {
			struct kvm_pit_config *cfg = arg;

			if (cfg == NULL || cfg->flags != 0) {
				errno = EINVAL;
				return -1;
			}
			/* A PIT with no in-kernel PIC cannot deliver its interrupt
			 * anywhere, so the kernel refuses it; a shim that accepted
			 * would hide a VMM that had the order backwards. */
			if (!g_irqchip_created) {
				errno = ENOENT;
				return -1;
			}
			g_pit_created = 1;
			return 0;
		}
		case KVM_IRQ_LINE: {
			struct kvm_irq_level *l = arg;

			if (l == NULL) {
				errno = EINVAL;
				return -1;
			}
			if (!g_irqchip_created) {
				errno = ENOENT;
				return -1;
			}
			/*
			 * Record every raise so a test can assert that a device
			 * asked for its interrupt at all -- and for a level
			 * trigger, count them, because a device that raises on
			 * every exit produces a storm that a test which only
			 * looks for "at least one" would call correct.
			 */
			if (l->irq < 32) {
				if (l->level)
					g_pic_line_high |= 1u << (l->irq & 31);
				else
					g_pic_line_high &= ~(1u << (l->irq & 31));
			}
			if (l->level) {
				if (l->irq < 32)
					g_irq_raised[(unsigned)l->irq & 31u]++;
				g_irq_level_now = (unsigned)l->irq;
				/*
				 * Deliver it the way the irqchip would: the PIC
				 * maps IRQ 1 to vector 0x21 (master base 0x20).
				 * Only when the guest has an IDT gate for it and
				 * IF is set, which is the condition the guest
				 * itself can observe.
				 */
				/*
				 * Delivery is NOT done here. The ioctl only records
				 * the line level; the stepping loop delivers while
				 * the line is high, which is what a level-triggered
				 * 8259 does. Delivering at the moment of the edge
				 * meant the second byte of an extended key was
				 * announced while the first byte's handler was still
				 * in service, the delivery was refused, and nothing
				 * ever retried it.
				 */
			}
			return 0;
		}
		case KVM_SET_IDENTITY_MAP_ADDR:
			return 0;
		case KVM_CREATE_VCPU:
			g_vcpu_created = 1;
			return FAKE_VCPU_FD;
		case KVM_SET_USER_MEMORY_REGION: {
			struct kvm_userspace_memory_region *m = arg;
			struct fake_region *r = NULL;
			int i, lowest = 0;

			/* A zero-size region deletes the matching slot, which is how
			 * a VMM unmaps memory. */
			if (m->memory_size == 0) {
				for (i = 0; i < g_nregions; i++)
					if (g_regions[i].used &&
					    g_regions[i].gpa == m->guest_phys_addr) {
						g_regions[i].used = 0;
						return 0;
					}
				errno = EINVAL;
				return -1;
			}

			/* Re-registering an existing guest range replaces it, as KVM
			 * does; otherwise take a free slot or extend the array. */
			for (i = 0; i < g_nregions; i++)
				if (g_regions[i].used &&
				    g_regions[i].gpa == m->guest_phys_addr) {
					r = &g_regions[i];
					break;
				}
			if (r == NULL)
				for (i = 0; i < g_nregions; i++)
					if (!g_regions[i].used) {
						r = &g_regions[i];
						break;
					}
			if (r == NULL && g_nregions < FAKE_MAX_REGIONS)
				r = &g_regions[g_nregions++];
			if (r == NULL) {
				fprintf(stderr, "fakekvm: out of memory-region slots "
					"(max %d)\n", FAKE_MAX_REGIONS);
				errno = ENOMEM;
				return -1;
			}

			r->host = (uint8_t *)(uintptr_t)m->userspace_addr;
			r->size = m->memory_size;
			r->gpa = m->guest_phys_addr;
			r->flags = m->flags;
			r->used = 1;

			if (getenv("FAKEKVM_REGION_DEBUG"))
				fprintf(stderr, "fakekvm: region hva=%p size=%llu "
					"gpa=%llx flags=%#x\n", (void *)r->host,
					(unsigned long long)r->size,
					(unsigned long long)r->gpa, r->flags);

			/* Primary region = lowest guest address (low RAM). The
			 * interpreter's flat fetch base comes from it; a ROM at the
			 * top of 4 GiB must never become that base. */
			for (i = 0; i < g_nregions; i++)
				if (g_regions[i].used &&
				    g_regions[i].gpa < g_regions[lowest].gpa)
					lowest = i;
			g_region = g_regions[lowest].host;
			g_region_size = g_regions[lowest].size;
			g_region_gpa = g_regions[lowest].gpa;
			return 0;
		}
		default:
			errno = ENOTTY;
			return -1;
		}
	}

	if (fd == FAKE_VCPU_FD) {
		switch (req) {
		case KVM_SET_CPUID2:
			return fake_set_cpuid2(arg);
		case KVM_GET_VCPU_MMAP_SIZE:
			return (int)MAX_RUN_PAGE;
		case KVM_GET_REGS:
			/* Publish RIP as it stands now: the VMM samples it before each
			 * entry to report the faulting instruction, so it must not be
			 * the value the previous KVM_RUN happened to leave behind. */
			g_regs.rip = (uint64_t)(uint32_t)cpu.eip;
			/* Also publish the live general registers. Without this the
			 * VMM's next KVM_SET_REGS (it rewrites them on every I/O
			 * exit) resets the guest to whatever the initial state was,
			 * and the guest silently restarts from a stale RIP. */
			g_regs.rax = cpu.gpr[R_AX];
			g_regs.rbx = cpu.gpr[R_BX];
			g_regs.rcx = cpu.gpr[R_CX];
			g_regs.rdx = cpu.gpr[R_DX];
			g_regs.rsi = cpu.gpr[R_SI];
			g_regs.rdi = cpu.gpr[R_DI];
			g_regs.rbp = cpu.gpr[R_BP];
			g_regs.rsp = cpu.gpr[R_SP];
			/*
			 * Publish RFLAGS.IF in the architectural bit 9.
			 *
			 * The VMM reads this to decide whether a HLT is a sleep or
			 * a stop: with IF set the guest is waiting to be
			 * interrupted, and the run loop keeps servicing devices.
			 * Leaving rflags at zero made every halted guest look
			 * finished, so the idle path never ran and no key was ever
			 * delivered.
			 */
			if (cpu.iflag)
				g_regs.rflags |= 0x200;
			else
				g_regs.rflags &= ~0x200ull;
			memcpy(arg, &g_regs, sizeof(g_regs));
			return 0;
		case KVM_SET_REGS:
			memcpy(&g_regs, arg, sizeof(g_regs));
			g_have_regs = 1;
			/* Installing registers is a reset: entry state comes from
			 * the VMM, so this genuinely tests its setup. */
			cpu.eip = g_regs.rip;
			cpu.db = 0;
			cpu.pm = 0;
			cpu.zf = 1;
			cpu.cf = 0;
			memset(cpu.gpr, 0, sizeof(cpu.gpr));
			/* Entry state from the VMM, including the boot-protocol
			 * registers a BIOS would leave behind. All four bytes: a
			 * truncating 16-bit copy of RBX left the boot image GPA at
			 * 0x0000 and sent the MBR looking at low memory. */
			cpu.gpr[R_AX] = (uint32_t)g_regs.rax;
			cpu.gpr[R_BX] = (uint32_t)g_regs.rbx;
			cpu.gpr[R_CX] = (uint32_t)g_regs.rcx;
			cpu.gpr[R_DX] = (uint32_t)g_regs.rdx;
			cpu.gpr[R_SI] = (uint32_t)g_regs.rsi;
			cpu.gpr[R_DI] = (uint32_t)g_regs.rdi;
			cpu.gpr[R_BP] = (uint32_t)g_regs.rbp;
			/* The VMM sets up the stack; the shim must not invent one.
			 * It used to hardcode 0x7C00 here, which hid the fact that
			 * vm_setup_real_mode() left RSP at 0 -- a guest that called
			 * a subroutine worked on the shim and faulted on KVM. */
			cpu.gpr[R_SP] = (uint32_t)g_regs.rsp;
			g_opsize16 = 0;
			g_addrsize32 = 0;
			cpu.lm = 0;
			g_paging = 0;
			/* Not g_gdt_valid/g_idt_valid: those track a descriptor
			 * table installed by KVM_SET_SREGS, which a register write
			 * does not disturb on real KVM. Clearing them here made the
			 * reset vector's first far jump a #GP, because the VMM's GDT
			 * was forgotten one ioctl later. */
			g_fault_vec = -1;
			/*
			 * Do NOT clear g_sregs here. KVM_SET_REGS carries only the
			 * general registers; segment bases belong to KVM_SET_SREGS and
			 * survive a register write on real KVM. Clearing them here
			 * threw away CS.base = 0xFFFF0000 between the two ioctls, so
			 * the reset vector at F000:FFF0 was fetched from linear
			 * 0x0000FFF0 (RAM, zeroes) and the first firmware boot died on
			 * a 0x00 opcode that the guest never executed.
			 */
			return 0;
		case KVM_GET_SREGS:
			/* Publish the current mode before the VMM reads it: a fault
			 * exit is decoded with these, and stale l/db bits would make
			 * an 8-byte gate look like a 16-byte one. */
			g_sregs.cs.l = cpu.lm;
			g_sregs.cs.db = cpu.db;
			g_sregs.efer = cpu.lm ? (g_sregs.efer | 0x100) : g_sregs.efer;
			/* The IDT the guest installed via LIDT, so the VMM can decode
			 * the gate that handled (or failed to handle) the fault. */
			if (g_idt_valid) {
				g_sregs.idt.base = g_idt_base;
				g_sregs.idt.limit = g_idt_limit;
			}
			memcpy(arg, &g_sregs, sizeof(g_sregs));
			return 0;
		case KVM_SET_SREGS:
			memcpy(&g_sregs, arg, sizeof(g_sregs));
			cpu.pm = (g_sregs.cr0 & 1) != 0;
			/*
			 * The VMM may install a GDT before the guest runs, and firmware
			 * jumps through it (a far jump reads its target descriptor)
			 * before it has loaded one of its own. Ignoring sregs.gdt made
			 * that first far jump a #GP with no useful message: the shim
			 * believed there was no descriptor table at all.
			 */
			if (g_sregs.gdt.base != 0) {
				g_gdt_base = g_sregs.gdt.base;
				g_gdt_limit = g_sregs.gdt.limit;
				g_gdt_valid = 1;
			}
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

/* glibc declares ioctl as variadic; match that and forward the rest. */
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
