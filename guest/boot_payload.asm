; guest/boot_payload.asm - milestone 7, part 2 of 2: the payload.
;
;   nasm -f bin -o boot_payload.bin boot_payload.asm
;
; Linked at 0x80000, not 0x100000 and not 0x7C00: sector 1 is not an image the
; VMM stages any more, it is data the MBR *reads off the disk* through virtio-blk
; and puts below the 0xA0000 hole. The MBR jumps to 0x80000 + 4, past the 'PAY1'
; magic it used to recognise the payload in the first place.
;
; The payload is 32-bit code entered by a jump from the MBR, so its first
; instruction is the first byte after the magic word.
;
; WHAT IT PROVES
;   1. It is running at all, and where: it prints the GPA the MBR passed in EBX.
;   2. That GPA is the one the VMM published in the boot-info header (0x5008).
;      The MBR could not have invented it: it came from the VMM's KVM_SET_REGS.
;      The VMM also stages the image at that GPA, so a match means the disk copy
;      and the staged copy describe the same image.
;   3. The staged MBR is intact in RAM: its signature at GPA+510 is 0x55AA,
;      which is the same 0xAA55 the VMM validated on the host side and the MBR
;      read back off the disk.
;
; This is the first payload in the project that arrived over a device driver
; rather than being pre-staged by the VMM, which is what makes milestone 7 a
; disk-controller milestone instead of a memory-copy one.

BITS 32
ORG 0x80000

; 'PAY1' at 0x80000, checked by the MBR, never executed (the MBR jumps past it
; to 0x80004). Keeping the magic first means the payload's entry point is a
; fixed offset from the load address, not something the payload has to compute.
    dd 0x31594150

    ; EBX holds the image GPA the MBR passed; `mov ax, 0x10` would keep only
    ; its low 16 bits, turning 0x100000 into 0x100010.
    mov ebp, ebx

    mov ax, 0x10
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov esp, 0x9F000

    mov esi, msg_running
    call puts

    cmp [0x5008], ebp           ; bootinfo: boot_image_gpa
    jne fail_gpa
    mov esi, msg_gpa
    call puts

    mov edi, ebp
    movzx esi, word [edi + 510]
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
