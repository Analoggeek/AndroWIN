; guest/crash.asm - negative control for milestone 3.
;
; Same entry path as idt.asm but WITHOUT an IDT install, then a deliberate
; fault. On real hardware (and in any correct VMM) this must triple-fault:
;
;   $ ./build/vmmon -g build/guest/crash.bin
;   error: fatal vCPU exit: SHUTDOWN (triple fault)
;   $ echo $?
;   1
;
; It exists so the test suite can prove that idt.bin's clean exit really is the
; IDT doing its job, not a VMM that silently swallows faults.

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
    mov ss, ax
    mov esp, 0x7C00

    ; No lidt. IDTR still holds its reset value (base 0, limit 0xFFFF), so
    ; vector 6 resolves through the real-mode IVT -- garbage here. The fault
    ; handler for #UD itself faults, and that second fault triple-faults.
    db 0x0F, 0x0B           ; UD2

    hlt
    jmp $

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
