/*
 * guest/lm_gas.s - GNU as fallback for guest/lm.asm (hosts without NASM).
 *
 *   as --32 -o lm.o lm_gas.s
 *   ld -m elf_i386 -Tguest/lm.ld -e _start --oformat binary -o lm.bin lm.o
 *
 * Same sequence as the NASM source: 32-bit PM -> CR4.PAE -> CR3 -> EFER.LME ->
 * CR0.PG -> 64-bit far jump -> serial write -> hlt. Page tables live at
 * physical 0x8000/0x9000/0xA000, placed by guest/lm.ld.
 *
 * ENCODING NOTE
 *   The two far jumps deliberately use different operand-size prefixes:
 *     32-bit mode:  0F EA + off32 + sel16  -- the *new* CS has D=1, so the
 *                                              offset is read as 32-bit and
 *                                              the current mode supplies the
 *                                              operand size.
 *     -> 64-bit:    EA + off32 + sel16     -- here only 16-bit operand size is
 *                                              available, so no 0x66; entering
 *                                              an L=1 segment makes the CPU read
 *                                              a 64-bit offset, and the low 32
 *                                              bits identify our address.
 *   Both are spelled as raw bytes because GNU as rewrites "ljmp" operands into
 *   its own relaxation form and the instruction lengths then stop matching the
 *   hand-checked layout.
 */
        .code16
        .section .text
        .globl _start
_start:
        cli
        lgdt    gdt32_desc
        movl    %cr0, %eax
        orl     $1, %eax
        movl    %eax, %cr0
        ljmp    $0x08, $pm32

        .code32
pm32:
        movw    $0x10, %ax
        movw    %ax, %ds
        movw    %ax, %es
        movw    %ax, %fs
        movw    %ax, %gs
        movw    %ax, %ss
        movl    $0x7C00, %esp

        movl    %cr4, %eax
        orl     $0x20, %eax             /* CR4.PAE */
        movl    %eax, %cr4

        movl    $0x8000, %eax           /* PML4 physical base */
        movl    %eax, %cr3

        movl    $0xC0000080, %ecx       /* IA32_EFER */
        rdmsr
        orl     $0x100, %eax            /* EFER.LME */
        wrmsr

        movl    %cr0, %eax
        orl     $0x80000001, %eax       /* CR0.PG | CR0.PE */
        movl    %eax, %cr0

        lgdt    gdt64_desc

        /* 0F EA off32:sel16 -- same-mode far jump into the 64-bit segment */
        .byte   0x0F, 0xEA
        .long   0x7C00 + (lm64 - _start)
        .word   0x08

        .code64
lm64:
        movw    $0x10, %ax
        movw    %ax, %ds
        movw    %ax, %es
        movw    %ax, %ss
        movl    $0x7C00, %esp

        /*
         * Operand-size-prefixed immediates, before anything else can go
         * wrong. Both of these are mis-sized by a decoder that assumes
         * the immediate width from the opcode alone, and the failure is
         * silent: the instruction consumes its own successor's bytes, so
         * the next branch is skipped and the guest runs on at the wrong
         * offset. `66 C7 85 disp32 imm16` is what OVMF's AmdSev path
         * executes two bytes before the call that decides whether SEV-ES
         * is active -- it is not a synthetic case.
         */
        movw    $0x1234, %ax
        pushq   %rax                   /* scratch slot at -8(%rbp) */
        movq    %rsp, %rbp
        /* 66 C7 45 F8 imm16 -- movw imm16, -8(%rbp) */
        .byte   0x66, 0xC7, 0x45, 0xF8
        .word   0xABCD
        cmpw    $0xABCD, -8(%rbp)
        jne     bad_imm
        /* 66 81 7D F8 imm16 -- cmpw imm16, -8(%rbp), ZF set */
        .byte   0x66, 0x81, 0x7D, 0xF8
        .word   0xABCD
        jne     bad_imm
        /* the unprefixed form must still take four bytes of immediate,
         * so 0x0000ABCD is what the 32-bit compare sees here */
        .byte   0x81, 0x7D, 0xF8, 0xCD, 0xAB, 0x00, 0x00
        jne     bad_imm
        /*
         * `66 ED` is `in ax, dx` -- a two-byte instruction. A decoder that
         * takes the operand width from the opcode instead of the 66 prefix
         * asks the host for four bytes, which a 16-bit register pair
         * cannot satisfy, and the exit is reported unhandled. Read COM1's
         * LSR: THRE is set on an idle transmitter, so AL must be non-zero.
         */
        movl    $0xDEADBEEF, %eax
        movw    $0x3FD, %dx
        .byte   0x66, 0xED              /* in ax, dx */
        testb   %al, %al
        jz      bad_imm
        /* a word IN writes AX and must leave the upper half of EAX
         * untouched; a four-byte IN would overwrite all of it */
        cmpl    $0xDEAD0000, %eax
        jb      bad_imm
        shrl    $16, %eax
        cmpl    $0xDEAD, %eax
        jne     bad_imm
        popq    %rax
        movl    $0x7C00 + (imm_ok - _start), %esi
        jmp     say

bad_imm:
        popq    %rax
        movl    $0x7C00 + (imm_bad - _start), %esi

/*
 * The verdict goes to COM1 first, on its own line, and the guest then
 * prints the greeting the milestone-4 test pins. Two lines rather than
 * one: an operand-size bug here makes the decoder resume mid-instruction,
 * so the failure shows up as a wrong greeting or no greeting at all, and
 * a run that says exactly which check broke is worth the extra bytes.
 */
say:
        movw    $0x3F8, %dx
1:      lodsb
        testb   %al, %al
        jz      2f
        outb    %al, %dx
        jmp     1b
2:      movl    $0x7C00 + (msg - _start), %esi
3:      lodsb
        testb   %al, %al
        jz      4f
        outb    %al, %dx
        jmp     3b
4:      hlt
        jmp     4b

imm_ok: .ascii  "long-mode immediates ok\n"
        .byte   0
imm_bad:.ascii  "long-mode immediates BROKEN\n"
        .byte   0
msg:    .ascii  "Hello from 64-bit long mode\n"
        .byte   0

/* ------------------------------------------------------------------ GDTs */
        .balign 8
gdt32_start:
        .quad   0x0000000000000000
gdt32_code:
        .word   0xFFFF
        .word   0x0000
        .byte   0x00
        .byte   0x9A
        .byte   0xCF
        .byte   0x00
gdt32_data:
        .word   0xFFFF
        .word   0x0000
        .byte   0x00
        .byte   0x92
        .byte   0xCF
        .byte   0x00
gdt32_end:
gdt32_desc:
        .word   gdt32_end - gdt32_start - 1
        .long   0x7C00 + (gdt32_start - _start)

        .balign 8
gdt64_start:
        .quad   0x0000000000000000
gdt64_code:
        .word   0xFFFF
        .word   0x0000
        .byte   0x00
        .byte   0x9A
        .byte   0xAF                     /* G=1, D=0, L=1 */
        .byte   0x00
gdt64_data:
        .word   0xFFFF
        .word   0x0000
        .byte   0x00
        .byte   0x92
        .byte   0xCF
        .byte   0x00
gdt64_end:
gdt64_desc:
        .word   gdt64_end - gdt64_start - 1
        .long   0x7C00 + (gdt64_start - _start)

/* ----------------------------------------------------------- page tables */
        .section .pg, "a"
        .balign 4096
pml4:
        .quad   0x9003                  /* present | writable -> PDPT */
        .fill   4088, 1, 0
pdpt:
        .quad   0xA003                  /* present | writable -> PD */
        .fill   4088, 1, 0
pd:
        .quad   0x0083                  /* 2 MiB page at 0: P | W | PS */
        .fill   4088, 1, 0
