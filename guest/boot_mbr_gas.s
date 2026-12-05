/*
 * guest/boot_mbr_gas.s - GNU as fallback for guest/boot_mbr.asm.
 *
 *   as --32 -o boot_mbr.o boot_mbr_gas.s
 *   ld -m elf_i386 -Ttext 0x7c00 -e _start --oformat binary -o boot_mbr.bin boot_mbr.o
 *
 * Exactly 512 bytes: the VMM checks the 0xAA55 signature at offset 510.
 */
        .code16
        .text
        .globl _start
_start:
        cli
        cmpw    $0xAA55, %ax
        jne     fail_ax

        xorw    %ax, %ax
        movw    %ax, %ds
        movw    %ax, %es
        movw    %ax, %ss
        movw    $0x7C00, %sp

        /* lgdt with a 16-bit operand: 0F 01 16 disp16. */
        .byte   0x0F, 0x01, 0x16
        .word   0x7C00 + (gdt_desc - _start)

        movl    %cr0, %eax
        orb     $1, %al
        movl    %eax, %cr0
        ljmp    $0x08, $pm32

fail_ax:
        xorw    %ax, %ax
        movw    %ax, %ds
        movw    $msg_ax, %si
        call    puts16
        hlt
1:      jmp     1b

puts16:
        pushw   %ax
        pushw   %dx
1:      lodsb
        testb   %al, %al
        jz      2f
        movw    $0x3F8, %dx
        outb    %al, %dx
        movw    $0xE9, %dx
        outb    %al, %dx
        jmp     1b
2:      popw    %dx
        popw    %ax
        ret

msg_ax: .ascii "boot: AX is not 0xAA55\n\0"

        .code32
pm32:
        movw    $0x10, %ax
        movw    %ax, %ds
        movw    %ax, %es
        movw    %ax, %fs
        movw    %ax, %gs
        movw    %ax, %ss
        movl    $0x9F000, %esp

        testl   %ebx, %ebx
        jnz     1f
        movl    0x5008, %ebx            /* bootinfo: boot_image_gpa */
1:
        movl    512(%ebx), %ecx
        cmpl    $0x31594150, %ecx       /* 'PAY1' */
        jne     fail_magic

        movl    %ebx, %eax
        addl    $512 + 4, %ebx          /* skip the magic */
        jmp     *%ebx

fail_magic:
        movl    $msg_magic, %esi
        call    puts32
        hlt
2:      jmp     2b

puts32:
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

msg_magic: .ascii "boot: payload magic missing\n\0"

/* GDT inside the first sector: only 512 bytes are in memory when the MBR runs. */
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

/* Pad to exactly one sector, then stamp 0x55AA at offset 510. `.fill` rather
 * than `.balign 512`, which would put the signature at 512 instead of 510. */
        .fill   510 - (. - _start), 1, 0
        .word   0xAA55
