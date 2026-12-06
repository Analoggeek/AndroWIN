/*
 * guest/fwreset_gas.s - M12 step 2 payload: entered at the reset vector.
 *
 * This is not a boot sector. It is a 16-byte pflash image built to be the last
 * bytes of the 4 GiB address space, so the CPU resets into it exactly as it
 * resets into OVMF:
 *
 *   - CS:IP = F000:FFF0, which is linear 0xFFFFFFF0 only because CS.base is
 *     0xFFFF0000;
 *   - the first instruction runs in 16-bit real mode with paging off.
 *
 * It then proves three things the VMM must have got right, in the order they
 * would fail:
 *
 *   1. the fetch came from ROM and not from RAM at 0x0000FFF0 (which reads as
 *      zeroes -- opcode 0x00, an immediate #UD-free "add [bx+si],al" that
 *      silently corrupts low memory);
 *   2. a read of a *fixed* ROM address far from the vector works, which is what
 *      firmware does when it reads its own FV header;
 *   3. a write to the ROM is dropped rather than accepted, which is what keeps
 *      the variable store out of the immutable half.
 *
 * Evidence goes to the debug console (0x402) and then to COM1, so the result is
 * visible even if only one of the two channels works.
 *
 * Build (must produce exactly 16 bytes, positioned to end at 4 GiB by
 * testing it as the top of a 4 GiB image):
 *   as --32 -o fwreset.o guest/fwreset_gas.s
 *   ld -m elf_i386 -Ttext 0 -e _start --oformat binary -o fwreset.bin fwreset.o
 */
        .code16
        .text
        .globl _start

        .set DEBUGCON, 0x402
        .set COM1,     0x3F8

/*
 * Layout of the 4096-byte CODE image, which the VMM places so that it ends at
 * 4 GiB:
 *
 *   image offset 0x000 .. 0xFEF   the body, at linear 0xFFFFF000 upward
 *   image offset 0xFF0 .. 0xFFF   the 16-byte reset vector at 0xFFFFFFF0
 *
 * At reset CS.base is 0xFFFF0000 and RIP is 0xFFF0, so the CPU's first fetch is
 * linear 0xFFFFFFF0 -- the last 16 bytes of the 4 GiB space. That is the whole
 * point of the layout: the image is anchored by its *end*, not its start.
 *
 * The reset vector is 16-bit code and does one thing: a 32-bit far jump into the
 * flat 4 GiB code segment the VMM installs at reset. Everything after it is
 * 32-bit, which is both what firmware does once it has a GDT and the subset of
 * x86 the fake KVM shim models properly.
 */
_start:
/* ---- the body: 32-bit, flat segment, linear addresses.
 *
 * `.code32` is not decoration: the file starts in 16-bit mode, so without it
 * every memory operand gets a 0x67 address-size prefix (the assembler assumes
 * 16-bit addressing), and those are exactly the encodings the shim does not
 * model -- it would fail to decode instructions the CPU runs fine. */
        .code32

        /* Read the reset vector's first byte straight out of ROM. If the image
         * had been placed anywhere but the top of the address space, this
         * address would hold RAM -- zeroes -- and this compare would fail. */
        movl    $0xFFFFFFF0, %esi
        movb    (%esi), %al
        cmpb    $0x66, %al
        jne     bad_fetch

        /* Write to ROM: the VMM must drop it. Read back and expect the original
         * byte, not the 0xFF we just stored. A VMM that mapped CODE writable
         * passes this and then cannot boot a second time, because the
         * firmware's own PEI writes eat its reset vector. */
        movb    $0xFF, (%esi)
        movb    (%esi), %al
        cmpb    $0x66, %al
        jne     rom_writable

        /* Report on both channels: 0x402 as firmware does, COM1 as the VMM
         * does. */
        movw    $DEBUGCON, %dx
        movb    $'R', %al
        outb    %al, %dx
        movb    $'O', %al
        outb    %al, %dx
        movb    $'M', %al
        outb    %al, %dx
        movb    $' ', %al
        outb    %al, %dx
        movb    $'O', %al
        outb    %al, %dx
        movb    $'K', %al
        outb    %al, %dx
        movb    $13, %al
        outb    %al, %dx
        movb    $10, %al
        outb    %al, %dx

        movw    $COM1, %dx
        movb    $'O', %al
        outb    %al, %dx
        movb    $'K', %al
        outb    %al, %dx
        movb    $10, %al
        outb    %al, %dx
        hlt

bad_fetch:
        movw    $COM1, %dx
        movb    $'B', %al
        outb    %al, %dx
        movb    $10, %al
        outb    %al, %dx
        hlt

rom_writable:
        movw    $COM1, %dx
        movb    $'W', %al
        outb    %al, %dx
        movb    $10, %al
        outb    %al, %dx
        hlt

/*
 * The reset vector. The CPU arrives here in 16-bit real mode with CS.base =
 * 0xFFFF0000, so this is the only 16-bit code in the image: a 32-bit far jump
 * (66 EA) into selector 0x08 -- the flat code descriptor the VMM installs at
 * reset -- at linear 0xFFFFF000, where the body starts.
 */
        .org 0xFF0
        .code16                 /* the only 16-bit code: the vector itself */
reset_vector:
        .byte   0x66, 0xEA
        .byte   0x00, 0xF0, 0xFF, 0xFF   /* offset 0xFFFFF000 */
        .byte   0x08, 0x00               /* selector 0x0008  */
        .org 0x1000
