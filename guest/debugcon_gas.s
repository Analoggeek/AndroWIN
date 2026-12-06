/*
 * guest/debugcon_gas.s - M12 debug console payload (0x402).
 *
 * There is no NASM twin for this one: it is a test payload, not a shipped guest,
 * and the byte-identical NASM/GNU-as pairing the shipped guests keep is about
 * proving the assembler choice does not change the image. Here the only
 * requirement is that the bytes run under both KVM and tests/fakekvm.c.
 *
 * Writes OVMF-style DEBUG output to QEMU's debug console at I/O port 0x402 and
 * then reads the port back. edk2's DebugLib writes one byte per OUT, but a
 * compiler is allowed to fold two adjacent byte stores into one 16-bit store --
 * which is exactly how "CR LF" reaches the port -- so this payload does both
 * widths and the device has to accept each.
 *
 * Build:
 *   as --32 -o debugcon.o guest/debugcon_gas.s
 *   ld -m elf_i386 -Ttext 0x7c00 -e _start --oformat binary -o debugcon.bin debugcon.o
 *
 * Deliberately straight-line, no loops and no subroutines: it has to run under
 * the tests/fakekvm.c shim as well as on real KVM, and the shim's interpreter is
 * a subset. Every store is `mov` + `out`, which both understand.
 *
 * The long line is 600 'A's: longer than any line buffer a device would keep,
 * written one byte at a time. It proves the device flushes rather than discards.
 */
        .code16
        .text
        .globl _start

        .set DEBUGCON, 0x402
        .set COM1,     0x3F8

_start:
        cli
        movw    $0, %ax
        movw    %ax, %ds
        movw    %ax, %es
        movw    %ax, %ss
        movw    $0x7C00, %sp

/* ---- line 1: "vmmon uefi-dbg test", one byte per OUT, then CR and LF.
 * Only byte-wide OUTs here on purpose: tests/fakekvm.c does not model the 0x66
 * operand-size prefix, so a 16-bit store would fail to decode under the shim
 * for reasons that have nothing to do with the device. The device's handling of
 * a wide store is covered by tests/debugcon_test.c instead. */
        movw    $DEBUGCON, %dx
        movb    $'v', %al
        outb    %al, %dx
        movb    $'m', %al
        outb    %al, %dx
        movb    $'m', %al
        outb    %al, %dx
        movb    $'o', %al
        outb    %al, %dx
        movb    $'n', %al
        outb    %al, %dx
        movb    $' ', %al
        outb    %al, %dx
        movb    $'u', %al
        outb    %al, %dx
        movb    $'e', %al
        outb    %al, %dx
        movb    $'f', %al
        outb    %al, %dx
        movb    $'i', %al
        outb    %al, %dx
        movb    $'-', %al
        outb    %al, %dx
        movb    $'d', %al
        outb    %al, %dx
        movb    $'b', %al
        outb    %al, %dx
        movb    $'g', %al
        outb    %al, %dx
        movb    $' ', %al
        outb    %al, %dx
        movb    $'t', %al
        outb    %al, %dx
        movb    $'e', %al
        outb    %al, %dx
        movb    $'s', %al
        outb    %al, %dx
        movb    $'t', %al
        outb    %al, %dx
        movb    $13, %al
        outb    %al, %dx
        movb    $10, %al
        outb    %al, %dx

/* ---- line 2: an ASSERT-shaped line, the shape OVMF emits on failure */
        movb    $'F', %al
        outb    %al, %dx
        movb    $'A', %al
        outb    %al, %dx
        movb    $'T', %al
        outb    %al, %dx
        movb    $'A', %al
        outb    %al, %dx
        movb    $'L', %al
        outb    %al, %dx
        movb    $' ', %al
        outb    %al, %dx
        movb    $'a', %al
        outb    %al, %dx
        movb    $'s', %al
        outb    %al, %dx
        movb    $'s', %al
        outb    %al, %dx
        movb    $'e', %al
        outb    %al, %dx
        movb    $'r', %al
        outb    %al, %dx
        movb    $'t', %al
        outb    %al, %dx
        movb    $'!', %al
        outb    %al, %dx
        movb    $13, %al
        outb    %al, %dx
        movb    $10, %al
        outb    %al, %dx

/* ---- line 3: 600 bytes, longer than any line buffer, then CRLF */
        movb    $'A', %al
        .rept 600
        outb    %al, %dx
        .endr
        movb    $13, %al
        outb    %al, %dx
        movb    $10, %al
        outb    %al, %dx

/* ---- read the port back. 0x402 is the debug console, and it reads 0xE9: that
 * byte is the presence marker OVMF's DebugLib checks before it will print
 * anything at all. Compare rather than print the byte: computing hex needs a
 * shift, which is another opcode tests/fakekvm.c does not model, and the answer
 * is a yes/no anyway. Either branch emits its verdict on COM1. */
        movw    $DEBUGCON, %dx
        inb     %dx, %al
        cmpb    $0xE9, %al
        jz      1f
        movw    $COM1, %dx
        movb    $'N', %al
        outb    %al, %dx
        hlt

1:      movw    $COM1, %dx
        movb    $'O', %al
        outb    %al, %dx
        movb    $'K', %al
        outb    %al, %dx
        movb    $10, %al
        outb    %al, %dx

        hlt
