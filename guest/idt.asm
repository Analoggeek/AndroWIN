; guest/idt.asm - milestone 3 payload: IDT + exception handling in 32-bit PM.
;
;   nasm -f bin -o idt.bin idt.asm
;
; WHAT THIS PROVES
;   Without an IDT, any fault triple-faults and the VMM sees KVM_EXIT_SHUTDOWN
;   with no clue which instruction was bad. With an IDT, the same fault lands in
;   our handler, prints the vector, and the guest keeps running. Every later
;   milestone (paging, long mode, real bootloaders) depends on this.
;
; SEQUENCE
;   1. real mode -> 32-bit protected mode (same path as pm.asm)
;   2. build a 32-entry IDT: #UD (6) and #GP (13) get real handlers, the rest
;      get a generic "unhandled" handler that halts
;   3. ud2            -> #UD   -> handler prints, continues
;   4. mov ds, 0x18   -> #GP   -> handler prints, continues  (selector is past
;                     the GDT limit, so this is a genuine #GP, not a fake)
;   5. print "done", hlt
;
; DELIBERATE SIMPLIFICATION
;   A real exception handler returns with IRET after fixing the saved
;   instruction pointer. These handlers instead jump straight to a known
;   continuation label, because this payload faults on purpose and never needs
;   to resume arbitrary code. Proper IRET + a full trap frame (and a stack per
;   privilege level via TSS) arrives in the interrupt-timing milestone, where
;   returning to the exact faulting instruction is the whole point.
;
; Output goes to both COM1 (0x3F8) and the debug port (0xE9), so the same
; payload is useful with a serial console and with the VMM's debug log.

BITS 16
ORG 0x7C00

start:
    cli
    lgdt [gdt_desc]
    mov eax, cr0
    or eax, 1
    mov cr0, eax
    jmp 0x08:pm32

BITS 32
pm32:
    mov ax, 0x10
    mov ds, ax
    mov es, ax
    mov fs, ax
    mov gs, ax
    mov ss, ax
    mov esp, 0x7C00

    ; ---- install the IDT (built statically, no runtime loop) ----
    lidt [idt_desc]         ; m16:32 pseudo-descriptor, dword ABS form

    ; ---- 1) undefined instruction ----
    ; 0F 0B is the architectural UD2: #UD, no error code. Spelled as bytes
    ; because the GNU as fallback assembles the same file layout and UD2 only
    ; exists since the Pentium Pro.
    db 0x0F, 0x0B

cont1:
    ; ---- 2) segment load past the GDT limit ----
    mov ax, 0x18            ; selector 3: GDT has 3 entries, limit 0x17
    mov ds, ax              ; -> #GP with error code 0x18

cont2:
    mov esi, msg_done
    call puts
    hlt
    jmp $


; ------------------------------------------------------------------ output
; puts: ESI -> NUL-terminated string. Writes each byte to COM1 and to the
; 0xE9 debug port. No libc, no BIOS: this is all we have.
puts:
    push eax
    push edx
.loop:
    lodsb
    test al, al
    jz .done
    mov dx, 0x3F8
    out dx, al
    mov dx, 0xE9
    out dx, al
    jmp .loop
.done:
    pop edx
    pop eax
    ret


; ----------------------------------------------------------------- handlers
handler_ud:
    mov esi, msg_ud
    call puts
    jmp cont1

handler_gp:
    mov esi, msg_gp
    call puts
    jmp cont2

handler_generic:
    mov esi, msg_generic
    call puts
    hlt
    jmp $

msg_ud:      db '#UD caught', 10, 0
msg_gp:      db '#GP caught', 10, 0
msg_generic: db 'unhandled exception', 10, 0
msg_done:    db 'done', 10, 0


; ------------------------------------------------------------------- tables
align 8
gdt_start:
    dq 0x0000000000000000
gdt_code:
    dw 0xFFFF
    dw 0x0000
    db 0x00
    db 0x9A
    db 0xCF
    db 0x00
gdt_data:
    dw 0xFFFF
    dw 0x0000
    db 0x00
    db 0x92
    db 0xCF
    db 0x00
gdt_end:

gdt_desc:
    dw gdt_end - gdt_start - 1
    dd gdt_start

; One 32-bit trap gate per vector: present, DPL 0, selector 0x08, type 0xF
; (trap: interrupts stay enabled while the handler runs).
;
; Three macros instead of one taking the handler as a parameter: NASM 3 refuses
; `&` and `>>` on a macro argument that is still a forward reference ("may only
; be applied to scalar values"). Each handler gets its own macro so the label
; stays a normal expression, and the two halves are written differently for the
; same reason -- `dw handler_ud` assembles fine, but nothing may be done to it
; until the final pass, so the high half uses a $$-relative value instead. Both
; halves agree because ORG 0x7C00 has no bits above 16.
%macro IDT_ENTRY_UD 0
    dw handler_ud                           ; handler offset 15:0
    dw 0x08                 ; code selector
    db 0x00                 ; IST / reserved
    db 0x8E                 ; P=1, DPL=0, 32-bit trap gate (0x0F)
    dw ((handler_ud - $$) >> 16)            ; handler offset 31:16
%endmacro

%macro IDT_ENTRY_GP 0
    dw handler_gp
    dw 0x08
    db 0x00
    db 0x8E
    dw ((handler_gp - $$) >> 16)
%endmacro

%macro IDT_ENTRY_GENERIC 0
    dw handler_generic
    dw 0x08
    db 0x00
    db 0x8E
    dw ((handler_generic - $$) >> 16)
%endmacro

align 8
idt:
%assign vec 0
%rep 32
%if vec == 6
    IDT_ENTRY_UD
%elif vec == 13
    IDT_ENTRY_GP
%else
    IDT_ENTRY_GENERIC
%endif
%assign vec vec+1
%endrep
idt_end:

idt_desc:
    dw idt_end - idt - 1
    dd idt
