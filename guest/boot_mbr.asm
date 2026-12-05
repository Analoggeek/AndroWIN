; guest/boot_mbr.asm - milestone 6, part 1 of 2: the MBR.
;
;   nasm -f bin -o boot_mbr.bin boot_mbr.asm     -> exactly 512 bytes
;
; The boot image is built from two separately assembled halves, because they are
; linked at two different addresses:
;
;   boot_mbr.bin  512 bytes at 0x7C00  (the VMM loads only this sector)
;   boot_payload.bin  at 0x100200      (the VMM stages the whole image at
;                                       0x100000, so payload byte 0 lands there)
;
; Assembling both halves as one flat binary at 0x7C00 was the mistake that cost
; this milestone its first afternoon: every absolute address in the payload
; (message pointers, `cmp eax, [0x5008]`) pointed at 0x7C00+ instead of
; 0x100200+, so the payload jumped into whatever happened to be at the wrong
; address and HLTed without printing a byte.
;
; WHAT THE MBR DOES
;   1. Check AX == 0xAA55 (were we loaded as a boot sector?).
;   2. Load a flat GDT, set CR0.PE, far jump to 32-bit code. A boot sector must
;      do this to address memory above 0x10FFEF: in real mode the highest
;      reachable physical address is 0x10FFEF, and our payload is at 0x100200+.
;   3. Find the image GPA (EBX from the VMM, or the boot-info header), check the
;      payload's 'PAY1' magic, and jump to payload+4.
;
; There is no disk controller in this milestone: the VMM stages the image in a
; reserved RAM window, so the boot sector's job is to find it, not to read it.

BITS 16
ORG 0x7C00

PAYLOAD_OFF equ 512             ; payload starts one sector into the image
HDR_IMAGE_GPA equ 0x5008        ; bootinfo: u64 boot_image_gpa

start:
    cli
    ; A BIOS-loaded boot sector always sees AX = 0xAA55. Check it before we
    ; clobber AX, so "booted by something that follows the convention" is a
    ; fact we can rely on rather than a hope.
    cmp ax, 0xAA55
    jne fail_ax

    xor ax, ax
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov sp, 0x7C00

    lgdt [gdt_desc]
    mov eax, cr0
    or al, 1                    ; CR0.PE
    mov cr0, eax
    jmp 0x08:pm32               ; 32-bit code selector, EBX preserved

fail_ax:
    xor ax, ax
    mov ds, ax
    mov si, msg_ax
    call puts16
    hlt
    jmp $

; 16-bit COM1/0xE9 writer: SI -> NUL-terminated string.
puts16:
    push ax
    push dx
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
    pop dx
    pop ax
    ret

msg_ax: db 'boot: AX is not 0xAA55', 10, 0

BITS 32
pm32:
    mov ax, 0x10
    mov ds, ax
    mov es, ax
    mov fs, ax
    mov gs, ax
    mov ss, ax
    mov esp, 0x9F000            ; below the EBDA, well clear of the image

    ; 1) Where is the image? EBX if the VMM supplied it, else the header.
    test ebx, ebx
    jnz .have_base
    mov ebx, [HDR_IMAGE_GPA]
.have_base:
    ; 2) The payload carries its own magic, so a wrong base fails here instead
    ;    of jumping into random bytes.
    mov ecx, [ebx + PAYLOAD_OFF]
    cmp ecx, 0x31594150         ; 'PAY1'
    jne fail_magic

    mov eax, ebx                ; payload's first argument: image GPA
    add ebx, PAYLOAD_OFF + 4    ; skip the magic the MBR just checked
    jmp ebx

fail_magic:
    mov esi, msg_magic
    call puts32
    hlt
    jmp $

; 32-bit COM1/0xE9 writer: ESI -> NUL-terminated string.
puts32:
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

msg_magic: db 'boot: payload magic missing', 10, 0

; -------------------------------------------------------------------- GDT
; Inside the first sector on purpose: only 512 bytes are in memory when the MBR
; runs, so a GDT placed after the payload would be read as zeros.
align 8
gdt_start:
    dq 0x0000000000000000
gdt_code:                       ; 0x08: flat 32-bit code
    dw 0xFFFF
    dw 0x0000
    db 0x00
    db 0x9A
    db 0xCF
    db 0x00
gdt_data:                       ; 0x10: flat 32-bit data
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

; One sector exactly, with the signature the VMM checks.
times 512 - ($ - $$) db 0
dw 0xAA55
