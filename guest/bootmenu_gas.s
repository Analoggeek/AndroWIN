/*
 * guest/bootmenu_gas.s - a guest that navigates a menu by keyboard.
 *
 *   as --32 -o bootmenu.o bootmenu_gas.s
 *   ld -m elf_i386 -Ttext 0x7c00 -e _start --oformat binary -o bootmenu.bin bootmenu.o
 *
 * No NASM twin: like debugcon_gas.s and pciscan_gas.s this is a test payload,
 * not a shipped guest. It exercises the port 0x60/0x64 + IRQ 1 path under the
 * shim; the byte-identical-twin rule applies to guests a release runs.
 *
 * ---------------------------------------------------------------------------
 * What this is, and what it is NOT
 * ---------------------------------------------------------------------------
 *
 * This is NOT a UEFI boot menu test. There is no UEFI firmware in this
 * environment to run: no OVMF in the tree, and the edk2-nightly release API
 * that would normally supply one returns nothing. A firmware boot menu cannot
 * be driven here, and a test that claimed to would be claiming something it
 * never did.
 *
 * What it does test is the layer underneath, which is the part the boot menu
 * actually depends on and the part that can be wrong independently:
 *
 *   - a *sequence* of keystrokes, not just one. Navigating a menu is Down,
 *     Down, Return; a guest that handles one key correctly and then wedges
 *     would pass a single-key test and fail a real menu.
 *   - arrow keys, which arrive as a 0xE0-prefixed two-byte extended sequence.
 *     The prefix is not a keystroke and must not be reported as one.
 *   - the release (break) codes that follow every press. A menu that treats a
 *     break code as a keypress moves two entries per press, or scrolls away
 *     entirely; this guest only acts on make codes, and printing what it saw
 *     makes that visible in the transcript.
 *   - Enter selecting. 0x1C is what both the firmware's ConSplitter and this
 *     guest must agree on.
 *
 * The output is one byte per *make* code on port 0xE9, then a newline. So
 * "Down,Down,Return" must produce exactly 0x50 0x50 0x1C '\n' -- the same
 * codes a real boot menu receives from the controller.
 *
 * ---------------------------------------------------------------------------
 * How it waits
 * ---------------------------------------------------------------------------
 *
 * `sti; hlt`, not a polling loop. A guest that spins on a register produces no
 * VM exits, so the VMM never runs the keyboard device and no scan code is ever
 * delivered -- the loop would time out no matter what the host typed. This is
 * the same reason a real machine's keyboard driver sleeps on an interrupt.
 */
/*
 * How many make codes the script is expected to deliver. "Down,Down,Return"
 * is three. Kept here rather than inferred so the guest stops on its own and a
 * stuck menu produces a timeout instead of a run that never ends.
 */
        .equ    MENU_KEYS, 3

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

        /* --- 0x60 <0x41>: interrupts on, translation on. --------------- */
        call    kbd_wait_in
        movb    $0x60, %al
        outb    %al, $0x64
        call    kbd_wait_in
        movb    $0x41, %al
        outb    %al, $0x60

        /* --- read it back with 0x20: must be 0x41. --------------------- */
        call    kbd_wait_in
        movb    $0x20, %al
        outb    %al, $0x64
        call    kbd_read_data
        cmpb    $0x41, %al
        jne     fail_config

        /* --- unmask IRQ 1 in the master PIC (0x21, clear bit 1). ------- */
        inb     $0x21, %al
        andb    $0xFD, %al
        outb    %al, $0x21

        /* --- install the IRQ 1 handler at vector 0x21. ----------------- */
        lidt    idt_desc

        /* Announce that the keyboard is up, so a transcript shows where
         * initialisation ended and key handling began. */
        movb    $'M', %al
        outb    %al, $0xE9

        /*
         * Wait for MENU_KEYS makes, one at a time, and echo each code.
         *
         * The budget is generous: the typist releases one token per run-loop
         * iteration once the queue drains, and a prefix byte plus its code
         * costs two separate interrupts.
         */
        movw    $60000, %cx
wait_loop:
        movb    have, %al
        testb   %al, %al
        jnz     got_byte
        sti
        hlt
        decw    %cx
        jnz     wait_loop
        jmp     timeout

got_byte:
        movb    $0, have
        movb    pending, %al

        /*
         * 0xE0 is a prefix, not a key. It says "the next byte is an extended
         * key", and a guest that reports it announces a key nobody pressed.
         * Remember it and wait for the real code.
         */
        cmpb    $0xE0, %al
        jne     check_break
        movb    $1, ext
        jmp     wait_again

check_break:
        /*
         * Bit 7 set is a release. A boot menu acts on the press; acting on
         * both halves moves two entries per keystroke. Skip it, and clear the
         * prefix flag either way -- E0 C8 is the *release* of the extended
         * key, so the flag is consumed by this byte whether it was a press or
         * a release.
         */
        testb   $0x80, %al
        jz      report

        /* A release of an extended key: the pair is complete. */
        movb    $0, ext
        jmp     wait_again

report:
        /*
         * A make code. Report it, clear the prefix, and count it.
         *
         * The prefix is not reported separately, so an extended Down arrives
         * as the single byte 0x50. That is the code the firmware's own
         * keyboard driver keys its menu on.
         */
        movb    $0, ext
        outb    %al, $0xE9
        incb    count
        /*
         * Compare the running count, not the scan code that was just
         * printed: AL still holds the code, and comparing that to a number
         * of keys is a category error that happens to assemble.
         */
        movb    count, %al
        cmpb    $MENU_KEYS, %al
        jb      wait_again

        /* Every key in the script was consumed: report and stop. */
        movb    $'\n', %al
        outb    %al, $0xE9
        jmp     done

wait_again:
        /*
         * Re-arm the budget: the remaining keys have their own settle time,
         * and a countdown shared with the first key would expire mid-menu on
         * a slow boot.
         */
        movw    $60000, %cx
        jmp     wait_loop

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

done:
        movb    $'\n', %al
        outb    %al, $0xE9
        /*
         * Stop for good: `cli` before `hlt` cannot be woken, so the run ends
         * here rather than printing the verdict again on the next interrupt.
         */
        cli
        hlt
        jmp     done

/* ------------------------------------------------------------------ */
/* IRQ 1 handler, vector 0x21 (master PIC base 0x20).                  */
/*                                                                     */
/* Reads one byte and hands it to the main loop. Deliberately does no   */
/* interpretation here: a handler that decided what a key meant would   */
/* have to run the menu logic with interrupts in a known state, and the */
/* 0xE0/break-code pairing is easier to get right in one place.         */
/* ------------------------------------------------------------------ */
irq1:
        movb    %al, saved_al
        inb     $0x60, %al
        movb    %al, pending
        movb    $1, have
irq1_eoi:
        movb    $0x20, %al
        outb    %al, $0x20
        movb    saved_al, %al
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
 * Keeps no state on the stack: a pushed counter that is re-pushed inside the
 * retry loop leaves the frame unbalanced on the timeout path.
 */
kbd_read_data:
        movw    $0x0400, %cx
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

/* Scratch state. Bytes, not words: nothing here needs 16-bit addressing, and
 * a byte is what the 8-bit loads/stores above use naturally. */
have:       .byte   0       /* a byte from the controller is waiting */
pending:    .byte   0       /* that byte */
ext:        .byte   0       /* the last byte was an 0xE0 prefix */
count:      .byte   0       /* make codes reported so far */
saved_al:   .byte   0

        .org    510
        .word   0xAA55
