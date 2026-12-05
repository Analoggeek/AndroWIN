; guest/hello.asm - milestone 9 test payload: a driver, not a byte sink.
;
; A flat 16-bit real-mode binary, not a boot sector. The VMM loads it at
; 0000:7C00 and jumps there, so ORG must match the load address.
;
;   nasm -f bin -o hello.bin hello.asm
;
; WHAT CHANGED FROM MILESTONE 1
;   Milestone 1 wrote straight to the THR and called it output. That works only
;   because our UART never blocks; on a real 16550 at any sane line rate it loses
;   every second character to a transmitter that was still busy. So this payload
;   does what a bootloader's serial driver has always done:
;
;     1. program the line: LCR <- 0x83 (DLAB | 8N1), divisor 1, LCR <- 0x03
;     2. for each byte: poll LSR until THRE is set, then write the THR
;     3. one last LSR poll after the string, so the final byte has shifted out
;        before we HLT -- a driver that stops at the last write truncates its
;        own output
;
; WHY THE DIVISOR IF THE VMM IGNORES IT
;   Because a driver that only works against a permissive device is not a driver.
;   The VMM keeps the divisor in the DLL/DLM latches and reads it back, so this
;   payload also proves the DLAB multiplexing is modelled: if port 0 were a plain
;   THR, the 0x01 and 0x00 written here would have gone to the console as control
;   characters and the readback would not match.
;
; Why DS is not set up: the VMM enters the guest with all segment bases 0, so
; DS:SI is just linear SI. ORG makes the assembler fold 0x7C00 into the offset.

BITS 16
ORG 0x7C00

COM1        equ 0x3F8
UART_THR    equ 0               ; write, DLAB=0
UART_DLL    equ 0               ; write, DLAB=1
UART_IER    equ 1
UART_DLM    equ 1               ; write, DLAB=1
UART_LCR    equ 3
UART_MCR    equ 4
UART_LSR    equ 5

LSR_THRE    equ 0x20
LSR_TEMT    equ 0x40

start:
    ; ---- line control: 8N1, DLAB on, divisor 1 (the fastest a real
    ;     16550 can run, which is what a VMM with no crystal should report).
    mov dx, COM1 + UART_LCR
    mov al, 0x83                ; DLAB | 8 bits, no parity, one stop bit
    out dx, al
    mov dx, COM1 + UART_DLL
    mov al, 0x01                ; divisor = 1
    out dx, al
    mov dx, COM1 + UART_DLM
    mov al, 0x00
    out dx, al
    mov dx, COM1 + UART_LCR
    mov al, 0x03                ; DLAB off, 8N1
    out dx, al

    ; ---- modem control: DTR | RTS | OUT2. Harmless without a modem, and it is
    ;      what every serial driver in the world does, so a device that chokes
    ;      on it chokes on real guests.
    mov dx, COM1 + UART_MCR
    mov al, 0x0B
    out dx, al

    mov si, msg
.next:
    lodsb                       ; al = [ds:si], si++
    test al, al
    jz .flush                   ; NUL -> wait for the last byte, then stop
    mov ah, al                  ; keep the byte: the poll needs a register
.wait_thre:
    mov dx, COM1 + UART_LSR
    in al, dx
    test al, LSR_THRE
    jz .wait_thre               ; transmitter busy -> poll again
    mov al, ah
    mov dx, COM1 + UART_THR
    out dx, al
    jmp .next

.flush:
    ; The last byte is in the holding register, not yet on the wire. A driver
    ; that HLTs here leaves it behind, so wait for the shifter too.
.wait_temt:
    mov dx, COM1 + UART_LSR
    in al, dx
    test al, LSR_TEMT
    jz .wait_temt

    ; ---- read the divisor back through the DLAB window and make sure the
    ;     latch, not the console, received it.
    mov dx, COM1 + UART_LCR
    mov al, 0x83
    out dx, al
    mov dx, COM1 + UART_DLL
    in al, dx
    cmp al, 0x01
    jne .bad_latch
    mov dx, COM1 + UART_DLM
    in al, dx
    test al, al
    jnz .bad_latch
    mov dx, COM1 + UART_LCR
    mov al, 0x03
    out dx, al

    mov si, msg_done
    call write_string
    call wait_empty
    hlt
    jmp $                       ; if the host ever resumes us, do not fall through

.bad_latch:
    mov si, msg_bad
    call write_string
    call wait_empty
    hlt
    jmp $

; ------------------------------------------------------------------ helpers

; SI -> NUL-terminated string, polled out one byte at a time.
write_string:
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

; Block until the transmitter is completely idle.
wait_empty:
    push ax
    push dx
.wait:
    mov dx, COM1 + UART_LSR
    in al, dx
    test al, LSR_TEMT
    jz .wait
    pop dx
    pop ax
    ret

msg      db 'Hello', 10, 0
msg_done db 'serial: divisor latch reads back', 10, 0
msg_bad  db 'serial: divisor latch clobbered', 10, 0
