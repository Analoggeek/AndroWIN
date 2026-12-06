/*
 * guest/pm_gas.s - GNU as fallback for guest/pm.asm (hosts without NASM).
 *
 *   as --32 -o pm.o pm_gas.s
 *   ld -m elf_i386 -Ttext 0x7c00 -e _start --oformat binary -o pm.bin pm.o
 *
 * Semantically identical to the NASM source: real mode -> load flat GDT ->
 * CR0.PE -> 32-bit far jump -> COM1 write -> hlt.
 */
        .code16
        .text
        .globl _start
_start:
        cli
        lgdt    gdt_desc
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

        movw    $0x3F8, %dx
        movl    $msg, %esi
1:      lodsb
        testb   %al, %al
        jz      2f
        outb    %al, %dx
        jmp     1b
2:      hlt
        jmp     2b

msg:    .ascii  "Hello from 32-bit protected mode\n\0"

        .balign 8
gdt_start:
        .quad   0x0000000000000000
gdt_code:
        .word   0xFFFF
        .word   0x0000
        .byte   0x00
        .byte   0x9A
        .byte   0xCF
        .byte   0x00
gdt_data:
        .word   0xFFFF
        .word   0x0000
        .byte   0x00
        .byte   0x92
        .byte   0xCF
        .byte   0x00
gdt_end:

gdt_desc:
        .word   gdt_end - gdt_start - 1
        .long   gdt_start
