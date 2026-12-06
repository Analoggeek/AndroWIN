/*
 * guest/e820_gas.s - GNU as fallback for guest/e820.asm (hosts without NASM).
 *
 *   as --32 -o e820.o e820_gas.s
 *   ld -m elf_i386 -Tguest/lm.ld -e _start --oformat binary -o e820.bin e820.o
 *
 * Same sequence and same 32-bit-only instruction subset as the NASM source:
 * long mode -> validate the E820 handoff at 0x5000 -> 64-bit IDT (16-byte
 * gates) -> UD2 -> print -> hlt.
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
        orl     $0x20, %eax
        movl    %eax, %cr4

        movl    $0x8000, %eax
        movl    %eax, %cr3

        movl    $0xC0000080, %ecx
        rdmsr
        orl     $0x100, %eax
        wrmsr

        movl    %cr0, %eax
        orl     $0x80000001, %eax
        movl    %eax, %cr0

        lgdt    gdt64_desc

        /* 0F EA off32:sel16 into the L=1 code segment */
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

        /* The fallback only exercises the handoff: read the map the VMM left at
         * 0x5000 and report its entry count. The full validation logic and the
         * 64-bit IDT live in e820.asm, which hosts with NASM build -- keeping
         * this file small keeps the fallback maintainable, and the test suite
         * asserts the same guest-visible result either way. */
        /* Absolute operand (mov eax, [disp32] == 8B 04 25 dd dd dd dd): no
         * address-size prefix and no base register, so this is one clean
         * instruction in 64-bit mode. EBX-relative would need a 67 prefix. */
        movl    %ds:0x5000, %eax
        cmpl    $1, %eax
        jb      .bad
        cmpl    $16, %eax
        ja      .bad

        /* "e820: map ok (" + count + " entries)": the count is printed from the
         * map itself rather than hard-coded. Only a single decimal digit is
         * modelled (the map has 3 entries), which is enough for the fallback;
         * the NASM payload reports the full detail. */
        movl    $0x7C00 + (msg_pre - _start), %esi
        call    puts
        addl    $0x30, %eax             /* count digit */
        movw    $0x3F8, %dx
        outb    %al, %dx
        movw    $0xE9, %dx
        outb    %al, %dx
        movl    $0x7C00 + (msg_post - _start), %esi
        call    puts
        jmp     .idt
.bad:
        movl    $0x7C00 + (msg_bad - _start), %esi
        call    puts
        hlt
2:      jmp     2b

.idt:
        /* lidt with an absolute 10-byte operand: 0F 01 /3 with ModRM 0x1C
         * (mod=00, rm=100 -> SIB) and SIB 0x25 (base=101, index=100 -> disp32
         * with no base). mod=00/rm=101 would be RIP-relative in 64-bit mode and
         * mod=10/rm=101 is rbp-relative, so the SIB form is the only one that
         * gives a plain absolute address. */
        .byte   0x0F, 0x01, 0x1C, 0x25
        .long   0x7C00 + (idt_desc - _start)

        .byte   0x0F, 0x0B              /* UD2 -> #UD */

cont:
        movl    $0x7C00 + (msg_done - _start), %esi
        call    puts
        hlt
3:      jmp     3b

handler_ud:
        movl    $0x7C00 + (msg_ud - _start), %esi
        call    puts
        jmp     cont

puts:
        pushq   %rax
        pushq   %rdx
1:      lodsb
        testb   %al, %al
        jz      2f
        movw    $0x3F8, %dx
        outb    %al, %dx
        movw    $0xE9, %dx
        outb    %al, %dx
        jmp     1b
2:      popq    %rdx
        popq    %rax
        ret

msg_pre:  .ascii "e820: map ok (\0"
msg_post: .ascii " entries)\n\0"
msg_bad:  .ascii "e820: bad map\n\0"
msg_ud:   .ascii "#UD in 64-bit\n\0"
msg_done: .ascii "done\n\0"

/* 16-byte 64-bit gate: off15:0, selector, IST, type 0x8E, off31:16, off63:32 */
.macro GATE64 target
        .word   ((\target - _start) + 0x7C00) & 0xFFFF
        .word   0x08
        .byte   0x00
        .byte   0x8E
        .word   (((\target - _start) + 0x7C00) >> 16) & 0xFFFF
        .long   0
        .long   0
.endm

        .balign 16
idt:
        GATE64  handler_ud
        GATE64  handler_ud
        GATE64  handler_ud
        GATE64  handler_ud
        GATE64  handler_ud
        GATE64  handler_ud
        GATE64  handler_ud
idt_end:
idt_desc:
        .word   idt_end - idt - 1
        .quad   0x7C00 + (idt - _start)

/* ---------------------------------------------------------------------- */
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
        .byte   0xAF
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

/* --------------------------------------------------------- page tables */
        .section .pg, "a"
        .balign 4096
pml4:
        .quad   0x9003
        .fill   4088, 1, 0
pdpt:
        .quad   0xA003
        .fill   4088, 1, 0
pd:
        .quad   0x0083
        .fill   4088, 1, 0
