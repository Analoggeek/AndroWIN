; guest/boot_payload.asm - milestone 6, part 2 of 2: the payload.
;
;   nasm -f bin -o boot_payload.bin boot_payload.asm
;
; Linked at 0x100200, not 0x7C00: the VMM stages the whole boot image at
; 0x100000, the MBR is image bytes 0..511, and the MBR jumps to image byte 516
; (after the 'PAY1' magic) which is guest physical 0x100000 + 0x204.
;
; The payload is 32-bit code entered by the MBR's far jump, so its first
; instruction is the first byte after the magic word.
;
; WHAT IT PROVES
;   1. It is running at all, and where: prints the GPA the MBR passed in.
;   2. That GPA is the one the VMM published in the boot-info header (0x5008).
;      The MBR could not have invented it: it came from the VMM's KVM_SET_REGS.
;   3. The staged MBR is intact in RAM: its signature at GPA+510 is 0x55AA,
;      which is the same 0xAA55 the VMM validated on the host side.
;
; This is the first payload in the project that is *not* at 0x7C00, which is
; what makes it a boot payload rather than a test blob.

BITS 32
ORG 0x100200

; 'PAY1' at 0x100200, checked by the MBR, never executed (the MBR jumps past it
; to 0x100204). Keeping the magic first means the payload's entry point is a
; fixed offset from the image base, not something the payload has to compute.
    dd 0x31594150

    mov ax, 0x10
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov esp, 0x9F000

    ; EAX = image GPA, handed over by the MBR in a register that survives the
    ; real -> protected mode transition.
    mov esi, msg_running
    call puts

    cmp eax, [0x5008]           ; bootinfo: boot_image_gpa
    jne fail_gpa
    mov esi, msg_gpa
    call puts

    mov edi, eax
    mov esi, [edi + 510]
    and esi, 0xFFFF
    cmp esi, 0xAA55
    jne fail_sig
    mov esi, msg_sig
    call puts

    mov esi, msg_done
    call puts
    hlt
    jmp $

fail_gpa:
    mov esi, msg_bad_gpa
    jmp fail
fail_sig:
    mov esi, msg_bad_sig
fail:
    call puts
    hlt
    jmp $

; 32-bit COM1/0xE9 writer: ESI -> NUL-terminated string.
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

msg_running: db 'boot: payload running', 10, 0
msg_gpa:     db 'boot: image GPA 0x100000 matches bootinfo', 10, 0
msg_sig:     db 'boot: staged MBR signature is 0xAA55', 10, 0
msg_done:    db 'boot: done', 10, 0
msg_bad_gpa: db 'boot: image GPA mismatch', 10, 0
msg_bad_sig: db 'boot: staged MBR has no 0x55AA', 10, 0
