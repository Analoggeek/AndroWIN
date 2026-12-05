/*
 * guest/hello_gas.s - byte-identical GNU as fallback for guest/hello.asm.
 *
 * Kept in the tree so the guest payload can be built on machines without NASM
 * (CI images, minimal containers). The Makefile prefers NASM when present and
 * falls back to this file.
 *
 * Build manually:
 *   as --32 -o hello.o hello_gas.s
 *   ld -m elf_i386 -Ttext 0x7c00 -e _start --oformat binary -o hello.bin hello.o
 *
 * Semantically identical to the NASM source: program the line (8N1, divisor
 * 1), poll LSR.THRE before every THR write, wait for LSR.TEMT at the end, then
 * read the divisor back through the DLAB window. No byte is written to the
 * console that was not first offered to a transmitter reported as free.
 */
        .code16
        .text
        .globl _start

        .set COM1,     0x3F8
        .set UART_THR, 0
        .set UART_DLL, 0
        .set UART_IER, 1
        .set UART_DLM, 1
        .set UART_LCR, 3
        .set UART_MCR, 4
        .set UART_LSR, 5

        .set LSR_THRE, 0x20
        .set LSR_TEMT, 0x40

_start:
/* ---- line control: 8N1, DLAB on, divisor 1 */
        movw    $COM1 + UART_LCR, %dx
        movb    $0x83, %al              /* DLAB | 8 bits, no parity, 1 stop */
        outb    %al, %dx
        movw    $COM1 + UART_DLL, %dx
        movb    $0x01, %al              /* divisor = 1 */
        outb    %al, %dx
        movw    $COM1 + UART_DLM, %dx
        movb    $0x00, %al
        outb    %al, %dx
        movw    $COM1 + UART_LCR, %dx
        movb    $0x03, %al              /* DLAB off, 8N1 */
        outb    %al, %dx

/* ---- modem control: DTR | RTS | OUT2 */
        movw    $COM1 + UART_MCR, %dx
        movb    $0x0B, %al
        outb    %al, %dx

        movw    $msg, %si
1:      lodsb                           /* al = [ds:si], si++ */
        testb   %al, %al
        jz      2f                      /* NUL -> flush the transmitter */
        movb    %al, %ah                /* keep the byte: the poll needs a reg */
3:      movw    $COM1 + UART_LSR, %dx
        inb     %dx, %al
        testb   $LSR_THRE, %al
        jz      3b                      /* transmitter busy -> poll again */
        movb    %ah, %al
        movw    $COM1 + UART_THR, %dx
        outb    %al, %dx
        jmp     1b

2:                              /* wait for the shifter too; the label has to
                                 * sit on the `movw`, like .wait_temt does in
                                 * the NASM source, or the branch lands one
                                 * instruction later and the bytes differ */
4:      movw    $COM1 + UART_LSR, %dx
        inb     %dx, %al
        testb   $LSR_TEMT, %al
        jz      4b

/* ---- the divisor must come back out of the latch, not the console */
        movw    $COM1 + UART_LCR, %dx
        movb    $0x83, %al
        outb    %al, %dx
        movw    $COM1 + UART_DLL, %dx
        inb     %dx, %al
        cmpb    $0x01, %al
        jne     7f
        movw    $COM1 + UART_DLM, %dx
        inb     %dx, %al
        testb   %al, %al
        jnz     7f
        movw    $COM1 + UART_LCR, %dx
        movb    $0x03, %al
        outb    %al, %dx

        movw    $msg_done, %si
        call    write_string
        call    wait_empty
        hlt
        jmp     .                       /* if resumed, do not fall through */

7:      movw    $msg_bad, %si
        call    write_string
        call    wait_empty
        hlt
        jmp     .

/* ------------------------------------------------------------------ helpers */
/* SI -> NUL-terminated string, polled out one byte at a time. */
write_string:
        pushw   %ax
        pushw   %dx
8:      lodsb
        testb   %al, %al
        jz      9f
        movb    %al, %ah
10:     movw    $COM1 + UART_LSR, %dx
        inb     %dx, %al
        testb   $LSR_THRE, %al
        jz      10b
        movb    %ah, %al
        movw    $COM1 + UART_THR, %dx
        outb    %al, %dx
        jmp     8b
9:      popw    %dx
        popw    %ax
        ret

/* Block until the transmitter is completely idle. */
wait_empty:
        pushw   %ax
        pushw   %dx
11:     movw    $COM1 + UART_LSR, %dx
        inb     %dx, %al
        testb   $LSR_TEMT, %al
        jz      11b
        popw    %dx
        popw    %ax
        ret

msg:      .ascii "Hello"
          .byte  10, 0
msg_done: .ascii "serial: divisor latch reads back"
          .byte  10, 0
msg_bad:  .ascii "serial: divisor latch clobbered"
          .byte  10, 0
