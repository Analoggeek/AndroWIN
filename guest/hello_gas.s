/*
 * guest/hello_gas.s - byte-identical GNU as fallback for guest/hello.asm.
 *
 * Kept in the tree so the guest payload can be built on machines without NASM
 * (CI images, minimal containers). The Makefile prefers NASM when present and
 * falls back to this file; both produce the same 24 bytes.
 *
 * Build manually:
 *   as --32 -o hello.o hello_gas.s
 *   ld -m elf_i386 -Ttext 0x7c00 -e _start --oformat binary -o hello.bin hello.o
 */
        .code16
        .text
        .globl _start
_start:
        movw    $0x3f8, %dx
        movw    $msg, %si
1:      lodsb
        testb   %al, %al
        jz      2f
        outb    %al, %dx
        jmp     1b
2:      hlt
        jmp     2b
msg:    .ascii  "Hello\n\0"
