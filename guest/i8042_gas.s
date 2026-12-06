/*
 * guest/i8042_gas.s - a guest that types on the PS/2 keyboard.
 *
 *   as --32 -o i8042.o i8042_gas.s
 *   ld -m elf_i386 -Ttext 0x7c00 -e _start --oformat binary -o i8042.bin i8042.o
 *
 * What it proves, and why each step is there:
 *
 *   0xAA self-test        the controller answers 0x55. A firmware checks this
 *                         before it trusts anything else; if it answers 0xFF the
 *                         guest concludes there is no keyboard at all.
 *   0x20/0x60 config      the command byte round-trips, which is how the guest
 *                         knows the controller accepted "interrupt on" rather
 *                         than dropping the write.
 *   0x21/0xA1 PIC unmask  IRQ 1 has to be unmasked in the master PIC. This VMM
 *                         does not emulate a PIC (KVM does), so the guest has to
 *                         program the real one through the standard ports.
 *   0x1C handler wait     the handler reads 0x60 and checks the byte.
 *
 * The key is delivered by the host, not by the guest: the guest only sets up
 * the hardware and waits. `--keys` or an SDL keypress is what produces it.
 *
 * Output goes to the 0xE9 debug port as one byte per status, so the test can
 * assert the exact sequence rather than parsing a sentence.
 */
        .code16
        .text
        .globl _start
_start:
        cli
        xorw    %ax, %ax
        movw    %ax, %ds
        movw    %ax, %es
        movw    %ax, %ss
        movw    $0x7C00, %sp
        sti

        /* --- 0xAA: controller self test. Expect 0x55 at 0x60. ----------- */
        call    kbd_wait_in
        movb    $0xAA, %al
        outb    %al, $0x64
        call    kbd_read_data           /* -> al */
        cmpb    $0x55, %al
        jne     fail_selftest
        movb    $'S', %al
        outb    %al, $0xE9

        /* --- 0x60 <0x41>: config byte, interrupts on, translation on. --- */
        call    kbd_wait_in
        movb    $0x60, %al
        outb    %al, $0x64
        call    kbd_wait_in
        movb    $0x41, %al
        outb    %al, $0x60

        /* --- read it back with 0x20: must be 0x41. ---------------------- */
        call    kbd_wait_in
        movb    $0x20, %al
        outb    %al, $0x64
        call    kbd_read_data
        cmpb    $0x41, %al
        jne     fail_config
        movb    $'C', %al
        outb    %al, $0xE9

        /* --- unmask IRQ 1 in the master PIC (port 0x21, clear bit 1). --- */
        inb     $0x21, %al
        andb    $0xFD, %al
        outb    %al, $0x21

        /* --- install the IRQ 1 handler at vector 0x21 in an IDT. ------- */
        lidt    idt_desc
        /*
         * Generous, because a prefix byte costs one wake-up and the count is
         * decremented on every iteration that finds no complete key.
         */
        movw    $0xFFFF, %bx

        /* --- wait for the host's key, then report. --------------------- */
        /*
         * A plain 16-bit countdown rather than `loop`: `loop` decrements the
         * whole of ECX and the shim's real-mode `movw $imm, %cx` leaves the
         * high half of ECX untouched (a real 8086 has no high half to leave),
         * so a `loop` here exits after a handful of iterations. decw/jnz
         * depends only on the 16-bit value.
         */
        movw    $60000, %cx
wait_loop:
        movb    got, %al
        testb   %al, %al
        jnz     got_key
        /*
         * Sleep, not spin.
         *
         * A guest that polls `got` in registers produces no VM exits at all,
         * so the VMM never gets a chance to run a device and the key is never
         * delivered -- the loop would count down and report a timeout no
         * matter what the host did. `sti; hlt` is how a machine with a
         * keyboard actually waits, and it is what makes the interrupt
         * delivery path observable.
         */
        sti
        hlt
        decw    %bx
        jnz     wait_loop
        jmp     timeout

got_key:
        movb    $'K', %al
        outb    %al, $0xE9
        movb    got, %al
        outb    %al, $0xE9
        jmp     done

fail_selftest:
        movb    $'X', %al
        outb    %al, $0xE9
        jmp     done

fail_config:
        movb    $'Y', %al
        outb    %al, $0xE9
        jmp     done

timeout:
        movb    $'T', %al
        outb    %al, $0xE9
        jmp     done

done:
        movb    $'\n', %al
        outb    %al, $0xE9
        /*
         * Stop for good. `cli` first, then a HLT loop: with interrupts off, a
         * halt cannot be woken, so the run ends here. A `hlt` with IF still
         * set would be legitimately woken by any later device interrupt and
         * the guest would print its verdict again -- which is exactly what a
         * keypress arriving after the report did.
         */
        cli
        hlt
        jmp     done

/* ------------------------------------------------------------------ */
/* IRQ 1 handler. The kernel's IRQ 1 arrives as vector 0x21 (master PIC */
/* base 0x20). It reads the scan code and stores it.                     */
irq1:
        /*
         * Save AX through a scratch byte in memory, not on the stack.
         *
         * `push %ax` / `pop %ax` is the obvious form and it is wrong here: the
         * shim's 16-bit push/pop and its iret have to agree about the frame,
         * and when they do not, `pop %ax` ends up writing the return IP into SP
         * -- the handler then falls through into the interrupted code instead
         * of returning to it, and the "next" scan code is consumed by the
         * wrong instruction. A byte in memory has no such coupling.
         */
        movb    %al, saved_al
        inb     $0x60, %al
        /*
         * An 0xE0 prefix is not a complete keystroke: it says "the next byte
         * is an extended key". Storing it and reporting would announce a key
         * the guest has not actually seen yet, and the real byte would arrive
         * in a later interrupt.
         */
        cmpb    $0xE0, %al
        jne     irq1_store
        /*
         * An extended key arrives as two bytes and both are already in the
         * controller's buffer when the interrupt fires, so the second one is
         * read here, inside the same handler. Waiting for a second interrupt
         * instead loses the race: the code byte is sitting there the whole
         * time, and the guest's own polling loop reads it as typeahead before
         * the next interrupt can happen. Real drivers read the prefix and the
         * code together for exactly this reason.
         */
        inb     $0x60, %al
irq1_store:
        movb    %al, got
irq1_eoi:
        /* EOI to the master PIC: this controller used the in-service bit  */
        /* and will never deliver another IRQ 1 until it is cleared.       */
        movb    $0x20, %al
        outb    %al, $0x20
        movb    saved_al, %al
        /*
         * `sti` before `iret` is the standard ending for an interrupt gate
         * handler, not an accident: the CPU clears IF on entry and `iret`
         * restores the interrupted FLAGS, so without this the next interrupt
         * is held off until the interrupted code happens to run `sti` again.
         * For a guest sitting in `sti; hlt` waiting for a two-byte key that
         * never comes.
         */
        sti
        iret

/* Wait until the controller is ready for a new command (IBF clear). */
kbd_wait_in:
        movw    $0xFFFF, %cx
kwi_loop:
        inb     $0x64, %al
        testb   $0x02, %al
        jz      kwi_ok
        loop    kwi_loop
kwi_ok:
        ret

/*
 * Wait for OBF then read 0x60. Returns the byte in AL, or 0xFF on timeout.
 *
 * Deliberately keeps no state on the stack: an earlier version pushed its
 * counter and re-pushed it inside the retry loop, which left the frame
 * unbalanced on the timeout path and made `ret` return to the wrong place. A
 * scratch word in memory and a plain counter have no such coupling -- and this
 * runs before the guest has anything else to save.
 */
kbd_read_data:
        movw    $0xFFFF, %cx
krd_loop:
        inb     $0x64, %al
        testb   $0x01, %al
        jnz     krd_ready
        decw    %cx
        jnz     krd_loop
        movb    $0xFF, %al
        ret
krd_ready:
        inb     $0x60, %al
        ret

/* ------------------------------------------------------------------ */
        .balign 8, 0
gdt:                            /* flat 16-bit code/data for the handler */
        .quad   0
        .quad   0x00009A000000FFFF     /* code, base 0, 64 KiB */
        .quad   0x000092000000FFFF     /* data, base 0, 64 KiB */
gdt_desc:
        .word   23
        .long   gdt

        .balign 16, 0
idt:
        .fill   0x21, 8, 0              /* vectors 0x00..0x20 unused */
        .word   irq1                    /* offset 15:0  */
        .word   0x08                    /* selector     */
        .byte   0                       /* zero         */
        .byte   0x8E                    /* present, DPL 0, 16-bit int gate */
        .word   0                       /* offset 31:16 */
idt_end:
idt_desc:
        .word   idt_end - idt - 1
        .long   idt

got:
        .byte   0
saved_al:
        .byte   0

        .org    510
        .word   0xAA55
