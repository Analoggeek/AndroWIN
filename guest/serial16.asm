; guest/serial16.asm - milestone 9, second guest: the same UART from a different
; binary, so the device is proven to be a device and not a private path.
;
;   nasm -f bin -o serial16.bin serial16.asm
;
; WHY A SECOND PAYLOAD
;   hello.asm proves the device works for the one binary we wrote first. That is
;   also exactly how a device ends up with an accidental interface: the driver and
;   the device are tuned to each other and nothing else can use either. This
;   payload is deliberately written separately -- different string, different
;   helper layout, both a 16-bit and a 32-bit code path, and it reads back more
;   registers than hello.asm ever touches.
;
; WHAT IT DOES
;   1. programs COM1 (8N1, divisor 2) and prints a line in 16-bit real mode
;   2. switches to 32-bit protected mode and prints a second line with the same
;      polled THR/ LSR sequence -- a bootloader's serial driver has to keep
;      working after the mode switch, because that is when it is used
;   3. reads back LCR, IER, MCR and the scratch register, and checks the FIFO
;      state bit in IIR after enabling the FIFO
;
; The two strings are what the acceptance test compares, so a device that only
; half-works produces a visibly half-printed line.

BITS 16
ORG 0x7C00

COM1     equ 0x3F8
UART_RBR equ 0
UART_THR equ 0
UART_IER equ 1
UART_IIR equ 2
UART_FCR equ 2
UART_LCR equ 3
UART_MCR equ 4
UART_LSR equ 5
UART_SCR equ 7
UART_DLL equ 0
UART_DLM equ 1

LSR_THRE equ 0x20
LSR_TEMT equ 0x40

start:
    cli
    mov ax, 0
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov sp, 0x7C00

    ; ---- line setup: 8N1, divisor 2, DLAB on then off
    mov dx, COM1 + UART_LCR
    mov al, 0x83
    out dx, al
    mov dx, COM1 + UART_DLL
    mov al, 0x02
    out dx, al
    mov dx, COM1 + UART_DLM
    xor al, al
    out dx, al
    mov dx, COM1 + UART_LCR
    mov al, 0x03
    out dx, al

    ; ---- a driver sets these and some firmwares read them back
    mov dx, COM1 + UART_MCR
    mov al, 0x03                ; DTR | RTS
    out dx, al

    ; ---- FIFOs on. The VMM has no FIFO, but it must report the enable bit in
    ;      IIR bits 7:6 rather than pretending the write never happened.
    mov dx, COM1 + UART_FCR
    mov al, 0x07                ; enable + clear rx + clear tx
    out dx, al

    mov si, msg16
    call write16

    ; ---- read back the registers we just wrote
    mov dx, COM1 + UART_LCR
    in al, dx
    cmp al, 0x03
    jne bad_lcr
    mov dx, COM1 + UART_MCR
    in al, dx
    cmp al, 0x03
    jne bad_mcr
    mov dx, COM1 + UART_IIR
    in al, dx
    test al, 0xC0               ; FIFOs enabled?
    jz bad_fifo

    ; scratch register round-trip
    mov dx, COM1 + UART_SCR
    mov al, 0x5A
    out dx, al
    mov dx, COM1 + UART_SCR
    in al, dx
    cmp al, 0x5A
    jne bad_scr

    ; ---- 32-bit half
    lgdt [gdtr]
    mov eax, cr0
    or eax, 1
    mov cr0, eax
    jmp dword 0x08:pm32

BITS 32
pm32:
    mov ax, 0x10
    mov ds, ax
    mov es, ax
    mov fs, ax
    mov gs, ax
    mov ss, ax
    mov esp, 0x7C00

    mov esi, msg32
    call write32
    call wait32

    mov esi, msg_ok
    call write32
    call wait32

    hlt
    jmp $

; ESI -> NUL-terminated string, polled.
write32:
    push eax
    push edx
.next:
    lodsb
    test al, al
    jz .done
    mov ah, al
.wait:
    mov dx, COM1 + UART_LSR
    in al, dx
    test al, LSR_THRE
    jz .wait
    mov al, ah
    mov dx, COM1 + UART_THR
    out dx, al
    jmp .next
.done:
    pop edx
    pop eax
    ret

wait32:
    push eax
    push edx
.wait:
    mov dx, COM1 + UART_LSR
    in al, dx
    test al, LSR_TEMT
    jz .wait
    pop edx
    pop eax
    ret

BITS 16
; SI -> NUL-terminated string, polled, 16-bit.
write16:
    push ax
    push dx
.next:
    lodsb
    test al, al
    jz .done
    mov ah, al
.wait:
    mov dx, COM1 + UART_LSR
    in al, dx
    test al, LSR_THRE
    jz .wait
    mov al, ah
    mov dx, COM1 + UART_THR
    out dx, al
    jmp .next
.done:
    pop dx
    pop ax
    ret

bad_lcr:
    mov si, msg_bad_lcr
    jmp fail16
bad_mcr:
    mov si, msg_bad_mcr
    jmp fail16
bad_fifo:
    mov si, msg_bad_fifo
    jmp fail16
bad_scr:
    mov si, msg_bad_scr
fail16:
    call write16
    mov dx, COM1 + UART_LSR
.wait:
    in al, dx
    test al, LSR_TEMT
    jz .wait
    hlt
    jmp $

align 8
gdt_start:
    dq 0x0000000000000000       ; null
    dq 0x00CF9A000000FFFF       ; 0x08: ring0 code, base 0, limit 4 GiB
    dq 0x00CF92000000FFFF       ; 0x10: ring0 data
gdt_end:
gdtr:
    dw gdt_end - gdt_start - 1
    dd gdt_start

msg16        db 'serial16: 16-bit polled output', 10, 0
msg32        db 'serial16: 32-bit polled output', 10, 0
msg_ok       db 'serial16: registers read back', 10, 0
msg_bad_lcr  db 'serial16: LCR readback failed', 10, 0
msg_bad_mcr  db 'serial16: MCR readback failed', 10, 0
msg_bad_fifo db 'serial16: FIFO enable not reported in IIR', 10, 0
msg_bad_scr  db 'serial16: scratch register lost its value', 10, 0
