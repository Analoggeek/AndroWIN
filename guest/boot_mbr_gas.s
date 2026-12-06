/*
 * guest/boot_mbr_gas.s - GNU as fallback for guest/boot_mbr.asm.
 *
 *   as --32 -o boot_mbr.o boot_mbr_gas.s
 *   ld -m elf_i386 -Ttext 0x7c00 -e _start --oformat binary -o boot_mbr.bin boot_mbr.o
 *
 * Exactly 512 bytes, 0xAA55 at offset 510: the VMM checks that signature, and
 * so does this loader when it reads sector 0 back off the disk.
 *
 * MILESTONE 7: a boot sector that contains a PCI bus scan and a virtio-blk
 * driver. It finds the virtio function, sizes and assigns its BAR, enables
 * memory space, brings the modern virtio queue up, and reads sector 0 and sector
 * 1 from the disk itself. Completions are polled (used.idx), because this VMM has
 * no interrupt routing yet and polling is what a driver on such a machine does.
 *
 * 512 bytes is the budget, so the layout is deliberate:
 *   * nothing is copied or cleared: the descriptor table, the request header and
 *     the status byte live at fixed offsets inside this very sector (it is RAM
 *     once loaded), and the avail/used rings sit in RAM the firmware never
 *     touched, so both rings are zero without a single store,
 *   * one output routine serves both modes (lodsb/outb are mode-independent),
 *   * the GDT is written as bytes with the "accessed" bits set, which is the
 *     only difference between a hand-made GDT and one the CPU has used.
 */
        .code16
        .text
        .globl _start

        .set LOAD,      0x80000         /* payload: below the 0xA0000 hole   */
        .set VIO,       0xFE000000      /* BAR0 address this driver assigns   */
        /*
         * All four queue structures live in high RAM that nothing has written:
         * the pages below 0xA0000 are the guest's own (stack, this sector,
         * payload), but 0xDF000 is untouched, so the descriptor table, the
         * avail ring and the used ring are zero when the driver points at them.
         * That is what makes a 512-byte driver possible: no clearing pass, and
         * only the fields that must be non-zero are ever stored.
         */
        .set BLKREQ,    0xDF000         /* request header, 16 bytes           */
        .set BLKSTAT,   0xDF010         /* status byte                        */
        .set AVAIL,     0xDF040         /* avail ring (flags, idx, ring...)   */
        .set USED,      0xDF080         /* used ring (flags, idx, elem...)    */
        .set DESC,      0x7C00 + 0x1B0  /* descriptor table, inside the MBR   */

_start:
        cli
        xorw    %ax, %ax
        movw    %ax, %ds
        movw    %ax, %es
        movw    %ax, %ss
        movw    $0x7C00, %sp

        .byte   0x0F, 0x01, 0x16
        .word   0x7C00 + (gdt_desc - _start)
        movl    %cr0, %eax
        orl     $1, %eax
        movl    %eax, %cr0
        ljmp    $0x08, $pm32

        .code32
/* ESI = NUL-terminated text; clobbers AL, DX. Lives in the 32-bit section on
 * purpose: assembled as 16-bit code, `mov dx, 0x3F8` would drop the 0x66 prefix
 * and decode as a 5-byte `mov edx, imm32` the moment it ran here. */
puts:   movw    $0x3F8, %dx
1:      lodsb
        testb   %al, %al
        jz      2f
        outb    %al, %dx
        jmp     1b
2:      ret

pm32:
        movw    $0x10, %ax
        movw    %ax, %ds
        movw    %ax, %es
        movw    %ax, %ss
        movl    $0x9F000, %esp

        /* -------------------------------------------------- PCI scan
         * Vendor 0x1AF4 / device 0x1042 on slots 0..31 of bus 0, config
         * mechanism #1. An empty slot reads all ones, so "no disk" is a compare
         * against 0xFFFFFFFF and there is nothing to time out on. EBP keeps the
         * slot's config address so no register has to be recomputed. */
        xorl    %ebx, %ebx
scan:   movl    %ebx, %ebp
        shll    $11, %ebp
        orl     $0x80000000, %ebp
        movw    $0xCF8, %dx
        movl    %ebp, %eax
        outl    %eax, %dx
        movw    $0xCFC, %dx
        inl     %dx, %eax
        cmpl    $0x10421AF4, %eax
        je      found
        incl    %ebx
        cmpl    $32, %ebx
        jb      scan
        jmp     fail

found:
        /* BAR0: write all ones (sizing handshake), then the base we want. The
         * reply to the probe is not even read -- this driver does not need the
         * size, and a function without a memory BAR ignores the whole thing. */
        movl    %ebp, %eax
        orl     $0x10, %eax
        movw    $0xCF8, %dx
        outl    %eax, %dx
        movw    $0xCFC, %dx
        movl    $0xFFFFFFFF, %eax
        outl    %eax, %dx               /* sizing handshake */
        movl    $VIO, %eax
        outl    %eax, %dx               /* assign the base  */

        /* Command register: memory space on. Without it a device ignores every
         * BAR access, and the next thing the guest does is exactly that. */
        movl    %ebp, %eax
        orl     $0x04, %eax
        movw    $0xCF8, %dx
        outl    %eax, %dx
        movw    $0xCFC, %dx
        .byte   0x66, 0xB8, 0x02, 0x00  /* mov ax, 2: the 16-bit form */
        .byte   0x66, 0xEF              /* out dx, ax                 */

        /* -------------------------------------------------- virtio bring-up
         * Modern layout in BAR0: common config at 0, notify at 0x1000, device
         * config at 0x2000. EBP becomes the BAR base: a disp32 absolute store
         * costs 10 bytes, an EBP-relative one 6.
         *
         * DRIVER_OK is only set after both reads: a driver may use a queue as
         * soon as it is enabled, and that ordering is the spec's, not a shortcut.
         */
        movl    $VIO, %ebp
        movb    $0x03, 0x14(%ebp)       /* status: ACK | DRIVER */
        movl    $USED, 0x30(%ebp)
        movl    $AVAIL, 0x28(%ebp)
        movl    $DESC, 0x20(%ebp)
        movw    $1, 0x1C(%ebp)          /* queue_enable: queue 0 is set up */

        /* ---- sector 0: read it, and let its signature prove the round trip.
         * EBX is already 0: the scan counted it down from 32 to the slot. */
        xorl    %ebx, %ebx
        call    read
        cmpw    $0xAA55, (LOAD + 510)
        jne     fail
        movl    $msg_sec0, %esi
        call    puts                    /* two lines: read + signature */

        /* ---- sector 1: the payload ---- */
        incl    %ebx
        call    read
        cmpl    $0x31594150, LOAD       /* 'PAY1' */
        jne     fail
        movl    $msg_pay, %esi
        call    puts

        movb    $0x07, 0x14(%ebp)       /* DRIVER_OK: queues are live */
        /* Hand the image GPA over in EBX, the milestone-6 convention the
         * payload checks against bootinfo. `mov` from an absolute address
         * keeps this to six bytes; the chain lives in the sector. */
        movl    0x5008, %ebx
        movl    $LOAD + 4, %eax
        jmp     *%eax                   /* past the 'PAY1' magic */

/* Read one region (8 sectors, starting at LBA in EBX) to LOAD. Sector 0 and the
 * payload both land at the same address: sector 0 is checked the moment it
 * arrives, then the payload read overwrites it.
 *
 * The payload is a fixed 4 KiB region, not "one sector": the image is padded to
 * whole sectors by the Makefile, so the region is always fully backed and the
 * MBR needs no size field to interpret. A payload that outgrows the region is a
 * build-time decision (change the constant here and the padding there), not
 * something a 512-byte loader can discover at run time. */
read:   movl    %ebx, BLKREQ + 8
        leal    1(%ebx), %eax
        movw    %ax, AVAIL + 2          /* avail.idx = LBA + 1 */
        movw    $0, AVAIL + 4           /* ring[0] = descriptor 0 */
        movw    $0, 0x1000(%ebp)        /* doorbell: queue 0 */
poll:   movw    USED + 2, %ax
        cmpw    AVAIL + 2, %ax
        jb      poll
        cmpb    $0, BLKSTAT             /* 0 = OK */
        jne     fail
        ret

fail:   movl    $msg_err, %esi
        call    puts
        hlt

/* Messages, NUL-terminated because they sit back to back and puts stops on a
 * zero. "read sector 0" and "signature ok" are adjacent, so one call prints
 * both; there is no "jumping to payload" line -- the payload announces itself,
 * and every byte here is a byte the driver cannot have. */
msg_sec0:   .asciz "boot: read sector 0 from disk\nboot: disk signature ok\n"
msg_pay:    .asciz "boot: payload found on disk\n"
msg_err:    .asciz "boot: no disk\n"

/* Descriptor chain, at DESC. It lives in this sector, so the queue points at
 * these bytes directly -- there is no loader to relocate a table and nothing to
 * copy. The 16-byte alignment is a virtio requirement, not a nicety. */
        .org    0x1B0
desc_tmpl:
        .long   BLKREQ, 0               /* [0] request header, readable   */
        .long   16
        .word   0x0001, 0x0001          /*     F_NEXT, next = 1           */
        .long   LOAD, 0                 /* [1] payload region, writable   */
        .long   4096
        .word   0x0003, 0x0002          /*     F_NEXT|F_WRITE, next = 2   */
        .long   BLKSTAT, 0              /* [2] status byte, writable      */
        .long   1
        .word   0x0002, 0x0000          /*     F_WRITE, end of chain      */

/* GDT inside the first sector: only 512 bytes are in memory when the MBR runs.
 * Accessed/dirty bits are already set (0x9B/0x93), so loading the data selectors
 * cannot take a not-present fault the way a hand-made 0x92/0x9A would. */
        .balign 8
gdt_start:
        .quad   0x0000000000000000
        .byte   0xFF, 0xFF, 0x00, 0x00, 0x00, 0x9B, 0xCF, 0x00
        .byte   0xFF, 0xFF, 0x00, 0x00, 0x00, 0x93, 0xCF, 0x00
gdt_end:
gdt_desc:
        .word   gdt_end - gdt_start - 1
        .word   gdt_start               /* base < 0x10000, so 16 bits do */
        .word   0

/* Pad to exactly one sector, then stamp 0x55AA at offset 510. `.fill` rather
 * than `.balign 512`, which would put the signature at 512 instead of 510. */
        .fill   510 - (. - _start), 1, 0
        .word   0xAA55
