/*
 * guest/idt_gas.s - GNU as fallback for guest/idt.asm (hosts without NASM).
 *
 *   as --32 -o idt.o idt_gas.s
 *   ld -m elf_i386 -Ttext 0x7c00 -e _start --oformat binary -o idt.bin idt.o
 *
 * Semantically identical to the NASM source: real mode -> 32-bit PM -> lidt ->
 * UD2 (#UD) -> bad selector (#GP) -> "done" -> hlt. Handlers jump to fixed
 * continuation labels instead of IRET, exactly like the NASM version.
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

        /* `lidt <abs>` here assembles to 0F 01 1D + disp32 (lidt m16&32,
         * absolute disp32) -- functionally identical to NASM's 0F 01 1E
         * + disp16 that the test asserts on the NASM build. */
        lidt    (idt_desc - _start) + 0x7C00

        .byte   0x0F, 0x0B              /* UD2  -> #UD */

cont1:
        movw    $0x18, %ax              /* past the GDT limit -> #GP */
        movw    %ax, %ds

cont2:
        movl    $msg_done, %esi
        call    puts
        hlt
1:      jmp     1b

/* ------------------------------------------------------------------ puts */
        .code32
puts:
        pushl   %eax
        pushl   %edx
1:      lodsb
        testb   %al, %al
        jz      2f
        movw    $0x3F8, %dx
        outb    %al, %dx
        movw    $0xE9, %dx
        outb    %al, %dx
        jmp     1b
2:      popl    %edx
        popl    %eax
        ret

/* -------------------------------------------------------------- handlers */
handler_ud:
        movl    $msg_ud, %esi
        call    puts
        jmp     cont1

handler_gp:
        movl    $msg_gp, %esi
        call    puts
        jmp     cont2

handler_generic:
        movl    $msg_generic, %esi
        call    puts
        hlt
1:      jmp     1b

msg_ud:      .ascii "#UD caught\n\0"
msg_gp:      .ascii "#GP caught\n\0"
msg_generic: .ascii "unhandled exception\n\0"
msg_done:    .ascii "done\n\0"

/* ---------------------------------------------------------------- tables */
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

/*
 * 32 trap gates, 32 vectors: present, DPL 0, selector 0x08, type 0xF.
 * Vectors 6 (#UD) and 13 (#GP) get real handlers; the rest get the generic one.
 *
 * The offsets are written as (label - _start) + 0x7C00 rather than just the
 * label: GNU as cannot shift a section-relative symbol (".text >> 16" is not a
 * constant), but a difference within one section is, and the load address is
 * fixed by the linker script flag -Ttext 0x7c00.
 */
        .balign 8
idt:
        .set    vec, 0
        .rept   32
        .if     (vec == 6)
        .word   ((handler_ud - _start) + 0x7C00)
        .elseif (vec == 13)
        .word   ((handler_gp - _start) + 0x7C00)
        .else
        .word   ((handler_generic - _start) + 0x7C00)
        .endif
        .word   0x08
        .byte   0x00
        .byte   0x8E
        .if     (vec == 6)
        .word   ((handler_ud - _start) + 0x7C00) >> 16
        .elseif (vec == 13)
        .word   ((handler_gp - _start) + 0x7C00) >> 16
        .else
        .word   ((handler_generic - _start) + 0x7C00) >> 16
        .endif
        .set    vec, vec + 1
        .endr
idt_end:

idt_desc:
        .word   idt_end - idt - 1
        .long   idt
