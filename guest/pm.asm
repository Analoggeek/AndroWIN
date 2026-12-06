; guest/pm.asm - milestone 2 payload: real mode -> 32-bit protected mode.
;
;   nasm -f bin -o pm.bin pm.asm
;
; Why the guest does the switch (not the VMM): setting CR0.PE and loading a GDT
; is guest policy. Keeping it in the guest means our VMM does not need a mode
; model, and the same code path is exercised that every real bootloader uses.
;
; What happens:
;   1. real mode: load a flat GDT, set CR0.PE, far jump to code selector 0x08
;   2. 32-bit: reload data segments, write a string to COM1 with OUT
;   3. HLT
;
; The GDT holds two descriptors, both base 0 / limit 4 GiB:
;   0x08 - 32-bit code, ring 0, read/execute
;   0x10 - 32-bit data, ring 0, read/write

BITS 16
ORG 0x7C00

start:
    cli                     ; no interrupts until we own the IDT
    lgdt [gdt_desc]         ; GDTR base is a 24-bit address in real mode

    mov eax, cr0
    or eax, 1               ; CR0.PE = 1
    mov cr0, eax

    ; A far jump is required: it flushes the instruction pipeline and reloads
    ; CS from the GDT. The 0x66 prefix makes the offset in this jmp 32-bit,
    ; which is how we enter a D=1 code segment from 16-bit mode.
    jmp 0x08:pm32

BITS 32
pm32:
    mov ax, 0x10            ; flat data selector
    mov ds, ax
    mov es, ax
    mov fs, ax
    mov gs, ax
    mov ss, ax
    mov esp, 0x7C00         ; stack grows down from the load address

    mov dx, 0x3F8           ; COM1 data port
    mov esi, msg
.next:
    lodsb                   ; al = [ds:esi], esi++
    test al, al
    jz .done
    out dx, al
    jmp .next
.done:
    hlt
    jmp .done

msg db 'Hello from 32-bit protected mode', 10, 0

; ---------------------------------------------------------------- GDT
align 8
gdt_start:
    dq 0x0000000000000000   ; null descriptor
gdt_code:                   ; 0x08
    dw 0xFFFF               ; limit 15:0
    dw 0x0000               ; base 15:0
    db 0x00                 ; base 23:16
    db 0x9A                 ; present, DPL0, code, read/accessed
    db 0xCF                 ; G=1, D=1, limit 19:16 = 0xF
    db 0x00                 ; base 31:24
gdt_data:                   ; 0x10
    dw 0xFFFF
    dw 0x0000
    db 0x00
    db 0x92                 ; present, DPL0, data, read/write
    db 0xCF
    db 0x00
gdt_end:

gdt_desc:
    dw gdt_end - gdt_start - 1
    dd gdt_start
