/*
 * guest/crash_gas.s - GNU as fallback for guest/crash.asm.
 *
 * Real mode -> 32-bit PM with no IDT, then UD2. Must triple-fault.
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
        movw    %ax, %ss
        movl    $0x7C00, %esp

        .byte   0x0F, 0x0B              /* UD2, no IDT installed */
        hlt
1:      jmp     1b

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
