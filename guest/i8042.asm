; ---------------------------------------------------------------------------
; guest/i8042.asm - a guest that types on the PS/2 keyboard.
;
; Byte-identical twin of guest/i8042_gas.s. NASM is authoritative here; the GNU
; as version is the fallback for a host without NASM. tests/run_tests.sh
; assembles both and diffs them, so a twin that drifts fails the suite instead
; of quietly changing what a NASM-less host runs.
;
; What it proves, and why each step is there:
;
;   0xAA self-test        the controller answers 0x55. A firmware checks this
;                         before it trusts anything else; if it answers 0xFF the
;                         guest concludes there is no keyboard at all.
;   0x20/0x60 config      the command byte round-trips, which is how the guest
;                         knows the controller accepted "interrupt on" rather
;                         than dropping the write.
;   0x21/0xA1 PIC unmask  IRQ 1 has to be unmasked in the master PIC. This VMM
;                         does not emulate a PIC (KVM does), so the guest has to
;                         program the real one through the standard ports.
;   0x1C handler wait     the handler reads 0x60 and checks the byte.
;
; The key is delivered by the host, not by the guest: the guest only sets up
; the hardware and waits. `--keys` or an SDL keypress is what produces it.
;
; Output goes to the 0xE9 debug port as one byte per status, so the test can
; assert the exact sequence rather than parsing a sentence.
; ---------------------------------------------------------------------------
        bits 16
        org 0x7C00

_start:
        cli
        xor     ax, ax
        mov     ds, ax
        mov     es, ax
        mov     ss, ax
        mov     sp, 0x7C00
        sti

; --- 0xAA: controller self test. Expect 0x55 at 0x60. ----------------------
        call    kbd_wait_in
        mov     al, 0xAA
        out     0x64, al
        call    kbd_read_data           ; -> al
        cmp     al, 0x55
        jne     fail_selftest
        mov     al, 'S'
        out     0xE9, al

; --- 0x60 <0x41>: config byte, interrupts on, translation on. --------------
        call    kbd_wait_in
        mov     al, 0x60
        out     0x64, al
        call    kbd_wait_in
        mov     al, 0x41
        out     0x60, al

; --- read it back with 0x20: must be 0x41. ---------------------------------
        call    kbd_wait_in
        mov     al, 0x20
        out     0x64, al
        call    kbd_read_data
        cmp     al, 0x41
        jne     fail_config
        mov     al, 'C'
        out     0xE9, al

; --- unmask IRQ 1 in the master PIC (port 0x21, clear bit 1). --------------
        in      al, 0x21
        and     al, 0xFD
        out     0x21, al

; --- install the IRQ 1 handler at vector 0x21 in an IDT. -------------------
        lidt    [idt_desc]
;
; Generous, because a prefix byte costs one wake-up and the count is
; decremented on every iteration that finds no complete key.
;
        mov     bx, 0xFFFF

; --- wait for the host's key, then report. ---------------------------------
;
; A plain 16-bit countdown rather than `loop`: `loop` decrements the whole of
; ECX and the shim's real-mode `mov cx, imm` leaves the high half of ECX
; untouched (a real 8086 has no high half to leave), so a `loop` here exits
; after a handful of iterations. dec/jnz depends only on the 16-bit value.
;
        mov     cx, 60000
wait_loop:
        mov     al, [got]
        test    al, al
        jnz     got_key
;
; Sleep, not spin.
;
; A guest that polls `got` in registers produces no VM exits at all, so the
; VMM never gets a chance to run a device and the key is never delivered --
; the loop would count down and report a timeout no matter what the host did.
; `sti; hlt` is how a machine with a keyboard actually waits, and it is what
; makes the interrupt delivery path observable.
;
        sti
        hlt
        dec     bx
        jnz     wait_loop
        jmp     timeout

got_key:
        mov     al, 'K'
        out     0xE9, al
        mov     al, [got]
        out     0xE9, al
        jmp     done

fail_selftest:
        mov     al, 'X'
        out     0xE9, al
        jmp     done

fail_config:
        mov     al, 'Y'
        out     0xE9, al
        jmp     done

timeout:
        mov     al, 'T'
        out     0xE9, al
        jmp     done

done:
        mov     al, 0x0A
        out     0xE9, al
;
; Stop for good. `cli` first, then a HLT loop: with interrupts off, a halt
; cannot be woken, so the run ends here. A `hlt` with IF still set would be
; legitimately woken by any later device interrupt and the guest would print
; its verdict again -- which is exactly what a keypress arriving after the
; report did.
;
        cli
        hlt
        jmp     done

; ---------------------------------------------------------------------------
; IRQ 1 handler. The kernel's IRQ 1 arrives as vector 0x21 (master PIC base
; 0x20). It reads the scan code and stores it.
; ---------------------------------------------------------------------------
irq1:
;
; Save AX through a scratch byte in memory, not on the stack.
;
; `push ax` / `pop ax` is the obvious form and it is wrong here: the shim's
; 16-bit push/pop and its iret have to agree about the frame, and when they do
; not, `pop ax` ends up writing the return IP into SP -- the handler then falls
; through into the interrupted code instead of returning to it, and the "next"
; scan code is consumed by the wrong instruction. A byte in memory has no such
; coupling.
;
        mov     [saved_al], al
        in      al, 0x60
;
; An 0xE0 prefix is not a complete keystroke: it says "the next byte is an
; extended key". Storing it and reporting would announce a key the guest has
; not actually seen yet, and the real byte would arrive in a later interrupt.
;
        cmp     al, 0xE0
        jne     irq1_store
;
; An extended key arrives as two bytes and both are already in the
; controller's buffer when the interrupt fires, so the second one is read here,
; inside the same handler. Waiting for a second interrupt instead loses the
; race: the code byte is sitting there the whole time, and the guest's own
; polling loop reads it as typeahead before the next interrupt can happen.
; Real drivers read the prefix and the code together for exactly this reason.
;
        in      al, 0x60
irq1_store:
        mov     [got], al
irq1_eoi:
; EOI to the master PIC: this controller used the in-service bit and will
; never deliver another IRQ 1 until it is cleared.
        mov     al, 0x20
        out     0x20, al
        mov     al, [saved_al]
;
; `sti` before `iret` is the standard ending for an interrupt gate handler, not
; an accident: the CPU clears IF on entry and `iret` restores the interrupted
; FLAGS, so without this the next interrupt is held off until the interrupted
; code happens to run `sti` again. For a guest sitting in `sti; hlt` waiting
; for a two-byte key that never comes.
;
        sti
        iret

; Wait until the controller is ready for a new command (IBF clear).
kbd_wait_in:
        mov     cx, 0xFFFF
kwi_loop:
        in      al, 0x64
        test    al, 0x02
        jz      kwi_ok
        loop    kwi_loop
kwi_ok:
        ret

; ---------------------------------------------------------------------------
; Wait for OBF then read 0x60. Returns the byte in AL, or 0xFF on timeout.
;
; Deliberately keeps no state on the stack: an earlier version pushed its
; counter and re-pushed it inside the retry loop, which left the frame
; unbalanced on the timeout path and made `ret` return to the wrong place. A
; scratch word in memory and a plain counter have no such coupling -- and this
; runs before the guest has anything else to save.
; ---------------------------------------------------------------------------
kbd_read_data:
        mov     cx, 0xFFFF
krd_loop:
        in      al, 0x64
        test    al, 0x01
        jnz     krd_ready
        dec     cx
        jnz     krd_loop
        mov     al, 0xFF
        ret
krd_ready:
        in      al, 0x60
        ret

; ---------------------------------------------------------------------------
        align 8, db 0
gdt:                            ; flat 16-bit code/data for the handler
        dq      0
        dq      0x00009A000000FFFF     ; code, base 0, 64 KiB
        dq      0x000092000000FFFF     ; data, base 0, 64 KiB
gdt_desc:
        dw      23
        dd      gdt

        align 16, db 0
idt:
        times 0x21 dq 0                ; vectors 0x00..0x20 unused
        dw      irq1                   ; offset 15:0
        dw      0x08                   ; selector
        db      0                      ; zero
        db      0x8E                   ; present, DPL 0, 16-bit int gate
        dw      0                      ; offset 31:16
idt_end:
idt_desc:
        dw      idt_end - idt - 1
        dd      idt

got:
        db      0
saved_al:
        db      0

        times 510 - ($ - $$) db 0
        dw      0xAA55
