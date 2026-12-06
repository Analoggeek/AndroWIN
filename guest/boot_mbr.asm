; guest/boot_mbr.asm - milestone 7, part 1 of 2: the MBR as a disk driver.
;
;   nasm -f bin -o boot_mbr.bin boot_mbr.asm     -> exactly 512 bytes
;
; Milestone 6 loaded the payload for the guest. This one does not: the MBR finds
; the virtio-blk function on the PCI bus, assigns its BAR, brings the queue up
; and reads both sectors off the disk itself. Everything it prints is therefore
; evidence that a read actually happened.
;
; The boot image is still two separately assembled halves, because they are
; loaded at two different addresses:
;
;   boot_mbr.bin      512 bytes at 0x7C00  (the VMM maps only this sector)
;   boot_payload.bin  at 0x80000           (the MBR reads it off sector 1)
;
; 512 bytes is the budget, so the layout is deliberate:
;   * nothing is copied or cleared: the descriptor table, the request header and
;     the status byte live at fixed offsets inside this very sector (it is RAM
;     once loaded), and the avail/used rings sit in RAM nothing has written, so
;     both rings are zero without a single store,
;   * one output routine serves every mode (lodsb/outb are mode-independent),
;   * the GDT is written as bytes with the accessed bits set, which is the only
;     difference between a hand-made GDT and one the CPU has used.
;
; WHAT THE MBR DOES
;   1. Check AX == 0xAA55 (were we loaded as a boot sector?).
;   2. Load a flat GDT and set CR0.PE. Protected mode is mandatory here: the BAR
;      lives at 0xFE000000 and real mode cannot address it.
;   3. Scan bus 0 for vendor 0x1AF4 / device 0x1042, size and assign BAR0,
;      enable memory space in the command register.
;   4. virtio 1.0 bring-up: publish the ring addresses, enable queue 0.
;   5. Read sector 0 and check 0xAA55 at LOAD+510, read sector 1 and check
;      'PAY1', then jump to the payload past its magic word.

BITS 16
ORG 0x7C00

LOAD        equ 0x80000             ; payload: below the 0xA0000 hole
VIO         equ 0xFE000000          ; BAR0 address this driver assigns
;
; All four queue structures live in high RAM that nothing has written: the pages
; below 0xA0000 are the guest's own (stack, this sector, payload), but 0xDF000 is
; untouched, so the descriptor table, the avail ring and the used ring are zero
; when the driver points at them. That is what makes a 512-byte driver possible:
; no clearing pass, and only the fields that must be non-zero are ever stored.
;
BLKREQ      equ 0xDF000             ; request header, 16 bytes
BLKSTAT     equ 0xDF010             ; status byte
AVAIL       equ 0xDF040             ; avail ring (flags, idx, ring...)
USED        equ 0xDF080             ; used ring (flags, idx, elem...)
DESC        equ 0x7C00 + 0x1B0      ; descriptor table, inside the MBR

start:
    cli
    xor ax, ax
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov sp, 0x7C00

    lgdt [gdt_desc]                 ; GDTR base is a 16-bit address in real mode
    mov eax, cr0
    or eax, 1                       ; CR0.PE = 1
    mov cr0, eax
    jmp 0x08:pm32                   ; CS is only reloaded by a far jump

; ESI = NUL-terminated text; clobbers AL, DX. This lives in the 32-bit section on
; purpose: assembled as 16-bit code, `mov dx, 0x3F8` would drop the 0x66 prefix
; and decode as a 5-byte `mov edx, imm32` the moment it ran here.
BITS 32
puts:
    mov dx, 0x3F8
.loop:
    lodsb
    test al, al
    jz .done
    out dx, al
    jmp .loop
.done:
    ret

pm32:
    mov ax, 0x10
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov esp, 0x9F000

    ; ---------------------------------------------------------- PCI scan
    ; Vendor 0x1AF4 / device 0x1042 on slots 0..31 of bus 0, config mechanism
    ; #1. An empty slot reads all ones, so "no disk" is a compare against
    ; 0xFFFFFFFF and there is nothing to time out on. EBP keeps the slot's
    ; config address so no register has to be recomputed.
    xor ebx, ebx
.scan:
    mov ebp, ebx
    shl ebp, 11
    or ebp, 0x80000000
    mov dx, 0xCF8
    mov eax, ebp
    out dx, eax
    mov dx, 0xCFC
    in eax, dx
    cmp eax, 0x10421AF4
    je .found
    inc ebx
    cmp ebx, 32
    jb .scan
    jmp fail

.found:
    ; BAR0: write all ones (sizing handshake), then the base we want. The reply
    ; to the probe is not even read -- this driver does not need the size, and a
    ; function without a memory BAR ignores the whole thing.
    mov eax, ebp
    or eax, 0x10
    mov dx, 0xCF8
    out dx, eax
    mov dx, 0xCFC
    mov eax, 0xFFFFFFFF
    out dx, eax                     ; sizing handshake
    mov eax, VIO
    out dx, eax                     ; assign the base

    ; Command register: memory space on. Without it a device ignores every BAR
    ; access, and the next thing the guest does is exactly that.
    mov eax, ebp
    or eax, 0x04
    mov dx, 0xCF8
    out dx, eax
    mov dx, 0xCFC
    mov ax, 2                       ; the 16-bit form of the command register
    out dx, ax

    ; ------------------------------------------------------ virtio bring-up
    ; Modern layout in BAR0: common config at 0, notify at 0x1000, device config
    ; at 0x2000. EBP becomes the BAR base: a disp32 absolute store costs 10
    ; bytes, an EBP-relative one 6.
    ;
    ; DRIVER_OK is only set after both reads: a driver may use a queue as soon
    ; as it is enabled, and that ordering is the spec's, not a shortcut.
    mov ebp, VIO
    mov byte [ebp + 0x14], 0x03     ; status: ACK | DRIVER
    mov dword [ebp + 0x30], USED
    mov dword [ebp + 0x28], AVAIL
    mov dword [ebp + 0x20], DESC
    mov word [ebp + 0x1C], 1        ; queue_enable: queue 0 is set up

    ; ---- sector 0: read it, and let its signature prove the round trip.
    ; EBX is already 0: the scan counted it down from 32 to the slot.
    xor ebx, ebx
    call read
    cmp word [LOAD + 510], 0xAA55
    jne fail
    mov esi, msg_sec0
    call puts                       ; two lines: read + signature

    ; ---- sector 1: the payload
    inc ebx
    call read
    cmp dword [LOAD], 0x31594150    ; 'PAY1'
    jne fail
    mov esi, msg_pay
    call puts

    mov byte [ebp + 0x14], 0x07     ; DRIVER_OK: queues are live
    ; Hand the image GPA over in EBX, the milestone-6 convention the payload
    ; checks against bootinfo. `mov` from an absolute address keeps this to six
    ; bytes; the chain lives in the sector.
    mov ebx, [0x5008]
    mov eax, LOAD + 4
    jmp eax                         ; past the 'PAY1' magic

; Read one region (8 sectors, starting at LBA in EBX) to LOAD. Sector 0 and the
; payload both land at the same address: sector 0 is checked the moment it
; arrives, then the payload read overwrites it.
;
; The payload is a fixed 4 KiB region, not "one sector": the image is padded to
; whole sectors by the Makefile, so the region is always fully backed and the MBR
; needs no size field to interpret. A payload that outgrows the region is a
; build-time decision (change the constant here and the padding there), not
; something a 512-byte loader can discover at run time.
read:
    mov [BLKREQ + 8], ebx
    lea eax, [ebx + 1]
    mov [AVAIL + 2], ax             ; avail.idx = LBA + 1
    mov word [AVAIL + 4], 0         ; ring[0] = descriptor 0
    mov word [ebp + 0x1000], 0      ; doorbell: queue 0
.poll:
    mov ax, [USED + 2]
    cmp ax, [AVAIL + 2]
    jb .poll
    cmp byte [BLKSTAT], 0           ; 0 = OK
    jne fail
    ret

fail:
    mov esi, msg_err
    call puts
    hlt

; Messages, NUL-terminated because they sit back to back and puts stops on a
; zero. "read sector 0" and "signature ok" are adjacent, so one call prints both;
; there is no "jumping to payload" line -- the payload announces itself, and
; every byte here is a byte the driver cannot have.
msg_sec0:   db 'boot: read sector 0 from disk', 10, 'boot: disk signature ok', 10, 0
msg_pay:    db 'boot: payload found on disk', 10, 0
msg_err:    db 'boot: no disk', 10, 0

; Descriptor chain, at DESC. It lives in this sector, so the queue points at
; these bytes directly -- there is no loader to relocate a table and nothing to
; copy. The 16-byte alignment is a virtio requirement, not a nicety.
times (0x1B0 - ($ - $$)) db 0
desc_tmpl:
    dq  BLKREQ                      ; [0] request header, readable
    dd  16
    dw  0x0001, 0x0001              ;     F_NEXT, next = 1
    dq  LOAD                        ; [1] payload region, writable
    dd  4096                        ; 8 sectors: a fixed, zero-padded region
    dw  0x0003, 0x0002              ;     F_NEXT|F_WRITE, next = 2
    dq  BLKSTAT                     ; [2] status byte, writable
    dd  1
    dw  0x0002, 0x0000              ;     F_WRITE, end of chain

; GDT inside the first sector: only 512 bytes are in memory when the MBR runs.
; Accessed/dirty bits are already set (0x9B/0x93), so loading the data selectors
; cannot take a not-present fault the way a hand-made 0x92/0x9A would.
times (8 - (($ - $$) % 8)) % 8 db 0
gdt_start:
    dq  0x0000000000000000
    db  0xFF, 0xFF, 0x00, 0x00, 0x00, 0x9B, 0xCF, 0x00
    db  0xFF, 0xFF, 0x00, 0x00, 0x00, 0x93, 0xCF, 0x00
gdt_end:
gdt_desc:
    dw  gdt_end - gdt_start - 1
    dw  gdt_start                   ; base < 0x10000, so 16 bits do
    dw  0

; Pad to exactly one sector, then stamp 0x55AA at offset 510.
times (510 - ($ - $$)) db 0
dw 0xAA55
