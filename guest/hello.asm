; guest/hello.asm - milestone 1 test payload
;
; A flat 16-bit real-mode binary, not a boot sector. The VMM loads it at
; 0000:7C00 and jumps there, so ORG must match the load address.
;
;   nasm -f bin -o hello.bin hello.asm
;
; What it does:
;   * walks a NUL-terminated string with LODSB
;   * emits each byte to COM1's data port (0x3F8) with OUT
;   * HLTs, which is an exit to the host in our VMM
;
; Why port 0x3F8 and not BIOS int 10h: we emulate no BIOS yet. A UART is the
; smallest possible "output device" and every later boot stage (SeaBIOS, Linux,
; Windows bootmgr) can use it too.
;
; Why DS is not set up: the VMM enters the guest with all segment bases 0, so
; DS:SI is just linear SI. ORG makes the assembler fold 0x7C00 into the offset.

BITS 16
ORG 0x7C00

start:
    mov si, msg             ; DS:SI -> message (DS base = 0)
    mov dx, 0x3F8           ; COM1 data register
.next:
    lodsb                   ; al = [si], si++
    test al, al
    jz .done                ; NUL -> stop
    out dx, al              ; 16550 TX -> host stdout
    jmp .next
.done:
    hlt                     ; KVM_EXIT_HLT
    jmp .done               ; if the host ever resumes us, do not fall through

msg db 'Hello', 10, 0
