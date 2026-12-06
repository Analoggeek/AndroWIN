/*
 * guest/serial16_gas.s - byte-identical GNU as fallback for guest/serial16.asm.
 *
 * Build manually:
 *   as --32 -o serial16.o serial16_gas.s
 *   ld -m elf_i386 -Ttext 0x7c00 -e _start --oformat binary \
 *       -o serial16.bin serial16.o
 *
 * Semantically identical to the NASM source: program COM1 (8N1, divisor 2),
 * print one line in 16-bit real mode with a polled LSR/THR loop, read back LCR,
 * MCR, IIR and the scratch register, then enter 32-bit protected mode and print
 * two more lines with the same polled loop.
 */
        .code16
        .text
        .globl _start

        .set COM1,     0x3F8
        .set UART_RBR, 0
        .set UART_THR, 0
        .set UART_IER, 1
        .set UART_IIR, 2
        .set UART_FCR, 2
        .set UART_LCR, 3
        .set UART_MCR, 4
        .set UART_LSR, 5
        .set UART_SCR, 7
        .set UART_DLL, 0
        .set UART_DLM, 1

        .set LSR_THRE, 0x20
        .set LSR_TEMT, 0x40

_start:
        cli
        movw    $0, %ax
        movw    %ax, %ds
        movw    %ax, %es
        movw    %ax, %ss
        movw    $0x7C00, %sp

/* ---- line setup: 8N1, divisor 2, DLAB on then off */
        movw    $COM1 + UART_LCR, %dx
        movb    $0x83, %al
        outb    %al, %dx
        movw    $COM1 + UART_DLL, %dx
        movb    $0x02, %al
        outb    %al, %dx
        movw    $COM1 + UART_DLM, %dx
        xorb    %al, %al
        outb    %al, %dx
        movw    $COM1 + UART_LCR, %dx
        movb    $0x03, %al
        outb    %al, %dx

/* ---- a driver sets these and some firmwares read them back */
        movw    $COM1 + UART_MCR, %dx
        movb    $0x03, %al              /* DTR | RTS */
        outb    %al, %dx

/* ---- FIFOs on: the enable bit must show up in IIR bits 7:6 */
        movw    $COM1 + UART_FCR, %dx
        movb    $0x07, %al              /* enable + clear rx + clear tx */
        outb    %al, %dx

        movw    $msg16, %si
        call    write16

/* ---- read back the registers we just wrote */
        movw    $COM1 + UART_LCR, %dx
        inb     %dx, %al
        cmpb    $0x03, %al
        jne     bad_lcr
        movw    $COM1 + UART_MCR, %dx
        inb     %dx, %al
        cmpb    $0x03, %al
        jne     bad_mcr
        movw    $COM1 + UART_IIR, %dx
        inb     %dx, %al
        testb   $0xC0, %al              /* FIFOs enabled? */
        jz      bad_fifo

        movw    $COM1 + UART_SCR, %dx   /* scratch register round-trip */
        movb    $0x5A, %al
        outb    %al, %dx
        movw    $COM1 + UART_SCR, %dx
        inb     %dx, %al
        cmpb    $0x5A, %al
        jne     bad_scr

/* ---- 32-bit half */
        lgdt    gdtr
        movl    %cr0, %eax
        orl     $1, %eax
        movl    %eax, %cr0
/* NASM's `jmp dword 0x08:pm32` in 16-bit code emits a 32-bit offset behind a
 * 0x66 prefix (8 bytes); GNU as would emit the 16-bit form, so the encoding is
 * spelled out here to keep the image byte-identical to the NASM build. */
        .byte   0x66, 0xEA
        .long   pm32
        .word   0x08

        .code32
pm32:
        movw    $0x10, %ax
        movw    %ax, %ds
        movw    %ax, %es
        movw    %ax, %fs
        movw    %ax, %gs
        movw    %ax, %ss
        movl    $0x7C00, %esp

        movl    $msg32, %esi
        call    write32
        call    wait32

        movl    $msg_ok, %esi
        call    write32
        call    wait32

        hlt
        jmp     .                       /* if resumed, do not fall through */

/* ESI -> NUL-terminated string, polled. */
write32:
        pushl   %eax
        pushl   %edx
1:      lodsb
        testb   %al, %al
        jz      2f
        movb    %al, %ah
3:      movw    $COM1 + UART_LSR, %dx
        inb     %dx, %al
        testb   $LSR_THRE, %al
        jz      3b
        movb    %ah, %al
        movw    $COM1 + UART_THR, %dx
        outb    %al, %dx
        jmp     1b
2:      popl    %edx
        popl    %eax
        ret

wait32:
        pushl   %eax
        pushl   %edx
4:      movw    $COM1 + UART_LSR, %dx
        inb     %dx, %al
        testb   $LSR_TEMT, %al
        jz      4b
        popl    %edx
        popl    %eax
        ret

        .code16
/* SI -> NUL-terminated string, polled, 16-bit. */
write16:
        pushw   %ax
        pushw   %dx
5:      lodsb
        testb   %al, %al
        jz      6f
        movb    %al, %ah
7:      movw    $COM1 + UART_LSR, %dx
        inb     %dx, %al
        testb   $LSR_THRE, %al
        jz      7b
        movb    %ah, %al
        movw    $COM1 + UART_THR, %dx
        outb    %al, %dx
        jmp     5b
6:      popw    %dx
        popw    %ax
        ret

bad_lcr:
        movw    $msg_bad_lcr, %si
        jmp     fail16
bad_mcr:
        movw    $msg_bad_mcr, %si
        jmp     fail16
bad_fifo:
        movw    $msg_bad_fifo, %si
        jmp     fail16
bad_scr:
        movw    $msg_bad_scr, %si
fail16:
        call    write16
        movw    $COM1 + UART_LSR, %dx
8:      inb     %dx, %al
        testb   $LSR_TEMT, %al
        jz      8b
        hlt
        jmp     .

        .balign 8, 0            /* NASM's `align 8` pads with zeros, not NOPs */
gdt_start:
        .quad   0x0000000000000000      /* null */
        .quad   0x00CF9A000000FFFF      /* 0x08: ring0 code, base 0, 4 GiB */
        .quad   0x00CF92000000FFFF      /* 0x10: ring0 data */
gdt_end:
gdtr:
        .word   gdt_end - gdt_start - 1
        .long   gdt_start

msg16:        .ascii "serial16: 16-bit polled output"
              .byte  10, 0
msg32:        .ascii "serial16: 32-bit polled output"
              .byte  10, 0
msg_ok:       .ascii "serial16: registers read back"
              .byte  10, 0
msg_bad_lcr:  .ascii "serial16: LCR readback failed"
              .byte  10, 0
msg_bad_mcr:  .ascii "serial16: MCR readback failed"
              .byte  10, 0
msg_bad_fifo: .ascii "serial16: FIFO enable not reported in IIR"
              .byte  10, 0
msg_bad_scr:  .ascii "serial16: scratch register lost its value"
              .byte  10, 0
