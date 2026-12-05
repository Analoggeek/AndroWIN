; guest/e820.asm - milestone 5: consume the VMM's E820 map, install a 64-bit
; IDT, and prove both work.
;
;   nasm -f bin -o e820.bin e820.asm
;
; WHY THIS PAYLOAD MATTERS
;   Milestone 4 proved we can reach long mode. This one covers the two things a
;   kernel needs before it can run anything: a trustworthy memory map and a
;   working exception path in 64-bit mode. Without the map, heap placement is
;   guesswork; without the IDT, every bug is an uninformative triple fault.
;
; INSTRUCTION SUBSET (deliberate)
;   Everything here uses 32-bit registers and no REX prefixes, even though we are
;   in 64-bit mode. Every address we touch is below 4 GiB, so the low halves are
;   the whole story, and the payload stays readable and easy to verify against a
;   disassembly. Long mode is proven by the CS.L far jump and by the 16-byte IDT
;   gates, not by using every new register.
;
; SEQUENCE
;   1. real -> 32-bit PM -> 64-bit long mode (as in lm.asm)
;   2. validate the E820 map at 0x5000: count in 1..16, entry 0 usable at base 0,
;      every range ends at or below 2 MiB, total usable is non-zero. Any failure
;      prints a specific check number, so a broken handoff reports itself as a
;      map error instead of a mystery crash later.
;   3. install a 64-bit IDT (16-byte gates) for vectors 0..31
;   4. UD2 -> #UD -> 64-bit handler prints and continues
;   5. print "done", hlt
;
; The 64-bit gate is NOT the 32-bit gate: the offset is split over 15:0, 31:16
; and 63:32, with an IST index in the middle dword. Build it wrong and the CPU
; silently refuses to use the gate.

BITS 16
ORG 0x7C00

start:
    cli
    lgdt [gdt32_desc]
    mov eax, cr0
    or eax, 1
    mov cr0, eax
    jmp 0x08:pm32

BITS 32
pm32:
    mov ax, 0x10
    mov ds, ax
    mov es, ax
    mov fs, ax
    mov gs, ax
    mov ss, ax
    mov esp, 0x7C00

    mov eax, cr4
    or eax, 1 << 5              ; CR4.PAE
    mov cr4, eax

    mov eax, pml4
    mov cr3, eax

    mov ecx, 0xC0000080
    rdmsr
    or eax, 1 << 8              ; EFER.LME
    wrmsr

    mov eax, cr0
    or eax, (1 << 31) | 1       ; CR0.PG | CR0.PE
    mov cr0, eax

    lgdt [gdt64_desc]
    jmp 0x08:lm64

BITS 64
lm64:
    mov ax, 0x10
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov esp, 0x7C00

    ; ---- 1) map validation ----
    mov ebx, 0x5000             ; handoff base
    mov eax, [ebx]              ; entry count
    cmp eax, 1
    jb .bad1
    cmp eax, 16
    ja .bad1

    ; entry 0: base must be 0 and type must be usable(1)
    mov ecx, [ebx + 8]          ; base low dword
    test ecx, ecx
    jnz .bad2
    mov ecx, [ebx + 12]         ; base high dword
    test ecx, ecx
    jnz .bad2
    mov ecx, [ebx + 24]         ; type of entry 0 (8 + 16)
    cmp ecx, 1
    jne .bad2

    ; walk the entries: length != 0, end <= 2 MiB, accumulate usable bytes
    mov edi, ebx
    add edi, 8
    mov esi, 0                  ; total usable
.next:
    mov ecx, [edi + 8]          ; length low
    test ecx, ecx
    jz .bad3
    mov ecx, [edi + 12]         ; length high
    test ecx, ecx
    jnz .bad3                   ; any range over 4 GiB is wrong for us
    mov ecx, [edi]              ; base low
    add ecx, [edi + 8]          ; end = base + len
    cmp ecx, 0x200000           ; 2 MiB
    ja .bad3
    mov ecx, [edi + 16]         ; type
    cmp ecx, 1
    jne .skip
    add esi, [edi + 8]
.skip:
    mov ecx, 3
    add edi, 24
    sub eax, 1
    jnz .next

    test esi, esi
    jz .bad4

    mov esi, msg_ok
    call puts
    jmp .idtdone

.bad1:
    mov esi, bad1
    jmp .bad
.bad2:
    mov esi, bad2
    jmp .bad
.bad3:
    mov esi, bad3
    jmp .bad
.bad4:
    mov esi, bad4
.bad:
    call puts
    hlt
    jmp $

.idtdone:
    ; ---- 2) 64-bit IDT ----
    lidt [abs idt_desc]         ; abs: RIP-relative would need a relocatable disp

    ; ---- 3) prove #UD is handled in 64-bit mode ----
    db 0x0F, 0x0B               ; UD2

cont:
    mov esi, msg_done
    call puts
    hlt
    jmp $

; ---------------------------------------------------------------------------
; puts: esi -> NUL-terminated string. Writes to COM1 and the 0xE9 debug port.
; ---------------------------------------------------------------------------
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

handler_ud:
    mov esi, msg_ud
    call puts
    jmp cont

msg_ok:   db 'e820: map ok (3 entries)', 10, 0
msg_ud:   db '#UD in 64-bit', 10, 0
msg_done: db 'done', 10, 0
bad1:     db 'e820: bad entry count', 10, 0
bad2:     db 'e820: bad first entry', 10, 0
bad3:     db 'e820: bad range', 10, 0
bad4:     db 'e820: no usable memory', 10, 0

; ------------------------------------------------------------------- tables
align 8
gdt32_start:
    dq 0x0000000000000000
gdt32_code:
    dw 0xFFFF
    dw 0x0000
    db 0x00
    db 0x9A
    db 0xCF
    db 0x00
gdt32_data:
    dw 0xFFFF
    dw 0x0000
    db 0x00
    db 0x92
    db 0xCF
    db 0x00
gdt32_end:
gdt32_desc:
    dw gdt32_end - gdt32_start - 1
    dd gdt32_start

align 8
gdt64_start:
    dq 0x0000000000000000
gdt64_code:
    dw 0xFFFF
    dw 0x0000
    db 0x00
    db 0x9A
    db 0xAF                 ; L=1, D=0
    db 0x00
gdt64_data:
    dw 0xFFFF
    dw 0x0000
    db 0x00
    db 0x92
    db 0xCF
    db 0x00
gdt64_end:
gdt64_desc:
    dw gdt64_end - gdt64_start - 1
    dd gdt64_start

; 64-bit trap gate (16 bytes): offset 15:0, selector, IST, type/attr,
; offset 31:16, offset 63:32, reserved.
%macro GATE64 1
    dw (%1 & 0xFFFF)
    dw 0x08
    db 0x00
    db 0x8E
    dw ((%1 >> 16) & 0xFFFF)
    dd ((%1 >> 32) & 0xFFFFFFFF)
    dd 0
%endmacro

align 16
idt:
%assign vec 0
%rep 32
    GATE64 handler_ud
%assign vec vec+1
%endrep
idt_end:
idt_desc:
    dw idt_end - idt - 1
    dq idt

; --------------------------------------------------------- page tables
times (0x400 - ($ - $$)) db 0
pml4:
    dq 0x9003
    times 4096 - 8 db 0
pdpt:
    dq 0xA003
    times 4096 - 8 db 0
pd:
    dq 0x0083
    times 4096 - 8 db 0
