; guest/boot_payload.asm - milestone 8: the payload drives two virtio devices.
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
; WHAT MILESTONE 7 PROVED, STILL CHECKED HERE
;   1. It is running at all, and where: it prints the GPA the MBR passed in EBX.
;   2. That GPA is the one the VMM published in the boot-info header (0x5008).
;      The MBR could not have invented it: it came from the VMM's KVM_SET_REGS.
;   3. The staged MBR is intact in RAM: its signature at GPA+510 is 0x55AA.
;
; WHAT MILESTONE 8 ADDS: THE KEYBOARD
;   1. Two virtio functions answer on one bus, each behind its own BAR: the disk
;      at 0xFE000000, the keyboard at 0xFE004000. Neither address is hard-coded
;      in the device; the guest assigns both.
;   2. The device config is a real region: select VIRTIO_INPUT_CFG_ID, read the ID
;      block, and check bustype/vendor. A virtio-input device whose ID block is
;      wrong is a device a Linux or Windows driver refuses to bind to.
;   3. The event queue is guest-ward: the driver hands the device empty buffers,
;      the device fills them with (type, code, value), and the guest prints the
;      key code it received. A press and a release arrive as separate events,
;      which is what lets a guest tell a key down from a key up at all.

BITS 32
ORG 0x80000

VIO_BLK     equ 0xFE000000          ; assigned by the MBR
VIO_KBD     equ 0xFE004000          ; the next 16 KiB window

; Keyboard ring memory, in RAM nothing has written. Same trick as the MBR:
; zeroed rings cost no clearing pass.
KDESC       equ 0xE0000
KAVAIL      equ 0xE0040
KUSED       equ 0xE0080
KEVENT      equ 0xE0100             ; one 8-byte event buffer
EVQ_SIZE    equ 4                   ; four buffers = one whole keypress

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

; ------------------------------------------------------------- the keyboard
    ; BAR0: size it, assign it one window above the disk's, enable memory
    ; space. Same handshake the MBR does, which is the point: the second
    ; function needs no special case.
    mov eax, 0x80002810         ; bus 0, slot 5, fn 0, BAR0
    mov dx, 0xCF8
    out dx, eax
    mov dx, 0xCFC
    mov eax, 0xFFFFFFFF
    out dx, eax                 ; sizing handshake
    mov eax, VIO_KBD
    out dx, eax                 ; assign the base

    mov eax, 0x80002804         ; slot 5, command register
    mov dx, 0xCF8
    out dx, eax
    mov dx, 0xCFC
    mov ax, 0x0002              ; memory space on
    out dx, ax

    mov ebx, VIO_KBD            ; EBX = keyboard BAR

    ; The ID block: select CFG_ID, then read the data window. The window is at
    ; device-config offset 8 -- the spec puts select/subsel/size and five
    ; reserved bytes in front of it -- and bustype 3 (USB) plus vendor 0x1AF4
    ; are what a driver checks before it trusts this device.
    mov byte [ebx + 0x2000], 1  ; CFG_SELECT <- VIRTIO_INPUT_CFG_ID
    mov byte [ebx + 0x2001], 0  ; subsel 0
    mov ax, [ebx + 0x2008]      ; ID_BUSTYPE
    cmp ax, 3
    jne fail_kbd
    mov ax, [ebx + 0x200A]      ; ID_VENDOR
    cmp ax, 0x1AF4
    jne fail_kbd
    mov esi, msg_kbd
    call puts

    ; Bring the event queue up: publish the three rings, enable queue 0. Only
    ; queue 0 (events) is used; queue 1 (status/LEDs) is left alone, because a
    ; device that never writes an LED does not need one.
    mov byte [ebx + 0x14], 0x03 ; status: ACK | DRIVER
    mov dword [ebx + 0x30], KUSED
    mov dword [ebx + 0x28], KAVAIL
    mov dword [ebx + 0x20], KDESC
    mov word [ebx + 0x1C], 1    ; queue_enable: queue 0

    ; Four descriptors, one per event buffer, all writable and chained by
    ; index. A keypress is press + SYN + release + SYN: four events, so four
    ; buffers is exactly one whole key.
    mov dword [KDESC + 0], KEVENT
    mov dword [KDESC + 4], 0
    mov dword [KDESC + 8], 8
    mov word [KDESC + 12], 0x0003   ; NEXT | WRITE
    mov word [KDESC + 14], 1

    mov dword [KDESC + 16], KEVENT + 8
    mov dword [KDESC + 20], 0
    mov dword [KDESC + 24], 8
    mov word [KDESC + 28], 0x0003
    mov word [KDESC + 30], 2

    mov dword [KDESC + 32], KEVENT + 16
    mov dword [KDESC + 36], 0
    mov dword [KDESC + 40], 8
    mov word [KDESC + 44], 0x0003
    mov word [KDESC + 46], 3

    mov dword [KDESC + 48], KEVENT + 24
    mov dword [KDESC + 52], 0
    mov dword [KDESC + 56], 8
    mov word [KDESC + 60], 0x0003
    mov word [KDESC + 62], 0

    ; avail: four chains of one buffer each, head = 0..3. The heads are in
    ; order because descriptor N writes KEVENT + 8*N: a ring that lists them
    ; as 1,2,3,0 deposits event 0 in the third buffer and the guest reads a SYN
    ; where it expects the keypress.
    mov word [KAVAIL + 0], 0    ; flags
    mov word [KAVAIL + 2], 4    ; idx = 4
    mov word [KAVAIL + 4], 0
    mov word [KAVAIL + 6], 1
    mov word [KAVAIL + 8], 2
    mov word [KAVAIL + 10], 3
    mov word [ebx + 0x1000], 0  ; doorbell: queue 0

    ; Poll the used ring until the device has answered four events, then print
    ; what arrived. One doorbell per event, on purpose: the device completes
    ; exactly the chains it was told about, so a driver that rings once and
    ; waits for four buffers waits forever. Re-ringing is what a real polling
    ; driver does between polls.
    ;
    ; The bound is two million doorbells: long enough that a device which is
    ; going to answer has answered, short enough that the no-keys case (which
    ; never gets an answer, by design) still finishes in a second or two.
    mov ecx, 2000000
.poll_kbd:
    mov word [ebx + 0x1000], 0  ; doorbell: queue 0
    movzx eax, word [KUSED + 2]
    cmp eax, 4
    jae .got_keys
    dec ecx
    jnz .poll_kbd
    mov esi, msg_nokey
    jmp fail

.got_keys:
    mov esi, msg_keys
    call puts
    mov esi, KEVENT
    call dump_event             ; event 0: key down
    mov esi, KEVENT + 16
    call dump_event             ; event 2: key up

    mov esi, msg_done
    call puts
    hlt
    jmp $

; ------------------------------------------------------------------- output

; ESI -> one 8-byte event. Prints the key code in hex and a direction word, so
; a press and a release of the same key are visibly different lines.
;
; struct virtio_input_event is u16 type, u16 code, u32 value -- so the key code
; is at offset 2 and the value is a full dword at offset 4. Reading the value
; as a word at 6 would always see the high half and print every event as a
; release.
dump_event:
    push eax
    push esi                    ; ESI is puts' argument register
    mov esi, msg_key
    call puts
    mov eax, [esp]              ; the event pointer we just pushed
    movzx eax, word [eax + 2]   ; code
    call hex4
    mov eax, [esp]
    mov eax, [eax + 4]          ; value: 1 down, 0 up
    test eax, eax
    jz .up
    mov esi, msg_down
    jmp .say
.up:
    mov esi, msg_up
.say:
    call puts
    pop esi
    pop eax
    ret

; EAX -> four hex digits on both consoles.
hex4:
    push ecx
    push eax
    ; Four 32-bit rotates walk all eight nibbles, so four of them print the TOP
    ; four -- zeros for any real key code. Park the 16 bits we care about in
    ; the top half first, and four rotates then emit exactly those nibbles,
    ; most significant first.
    shl eax, 16
    mov ecx, 4
.loop:
    rol eax, 4
    push eax
    and eax, 0xF
    cmp eax, 10
    jb .digit
    add eax, 'a' - 10 - '0'
.digit:
    add eax, '0'
    mov dx, 0x3F8
    out dx, al
    mov dx, 0xE9
    out dx, al
    pop eax
    loop .loop
    pop eax
    pop ecx
    ret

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

fail_gpa:
    mov esi, msg_bad_gpa
    jmp fail
fail_sig:
    mov esi, msg_bad_sig
    jmp fail
fail_kbd:
    mov esi, msg_nokbd
fail:
    call puts
    hlt
    jmp $

msg_running: db 'boot: payload running', 10, 0
msg_gpa:     db 'boot: image GPA 0x100000 matches bootinfo', 10, 0
msg_sig:     db 'boot: staged MBR signature is 0xAA55', 10, 0
msg_kbd:     db 'boot: keyboard found at 0xFE004000 (1af4:1041)', 10, 0
msg_keys:    db 'boot: key events from the device', 10, 0
msg_key:     db 'boot: key code 0x', 0
msg_down:    db ' down', 10, 0
msg_up:      db ' up', 10, 0
msg_done:    db 'boot: done', 10, 0
msg_nokbd:   db 'boot: no keyboard', 10, 0
msg_nokey:   db 'boot: keyboard sent no events', 10, 0
msg_bad_gpa: db 'boot: image GPA mismatch', 10, 0
msg_bad_sig: db 'boot: staged MBR has no 0x55AA', 10, 0
