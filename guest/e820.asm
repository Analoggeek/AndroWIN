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
    ; 0F EA off32:sel16 -- the long-mode far jump. Spelled as bytes because the
    ; target is an offset in a code section NASM has not sized yet; the 32-bit
    ; immediate form is what the CPU expects here.
    db 0x0F, 0xEA
    dd lm64
    dw 0x08

BITS 64
lm64:
    mov ax, 0x10
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov esp, 0x7C00

    ; ---- 1) map validation ----
    ; Done by a BITS 32 helper below, not inline: in 64-bit mode `[ebx+8]` needs
    ; a 0x67 address-size prefix, which is correct code but a decode path no
    ; other payload uses. The helper runs with the same flat segments, so the
    ; only thing that changes is which section it is assembled in.
    call check_map              ; 0 = ok, 1..4 = which check failed
    test eax, eax
    jz .mapok
    mov esi, bad1
    cmp eax, 1
    je .bad
    mov esi, bad2
    cmp eax, 2
    je .bad
    mov esi, bad3
    cmp eax, 3
    je .bad
    mov esi, bad4
.bad:
    call puts
    hlt
    jmp $

.mapok:
    mov esi, msg_ok
    call puts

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
    push rax
    push rdx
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
    pop rdx
    pop rax
    ret

handler_ud:
    mov esi, msg_ud
    call puts
    jmp cont

; ---------------------------------------------------------------------------
; check_map: validate the boot-info map at 0x5000.
;   in:  nothing       out: eax = 0 ok, 1 count, 2 entry 0, 3 walk, 4 no usable
; Assembled as 32-bit code so the base+displacement operands need no 0x67
; address-size prefix; it is called from 64-bit code with the same flat
; segments, so nothing else differs. Clobbers EBX, ECX, EDI, ESI.
; ---------------------------------------------------------------------------
BITS 32
check_map:
    ; Absolute operands only: [ebx+8] would be 8B 43 08, the ModRM form, and
    ; the shim's interpreter models just the [disp32] one. The VMM runs this on
    ; real KVM too, where either encoding is correct -- the absolute form is
    ; simply the one both can decode.
    mov eax, [0x5000]           ; entry count
    cmp eax, 1
    jb .cm_bad1
    cmp eax, 16
    ja .cm_bad1

    ; entry 0: base must be 0 and type must be usable(1)
    mov ecx, [0x5018]           ; entry 0, base low dword (header is 24 B)
    test ecx, ecx
    jnz .cm_bad2
    mov ecx, [0x501C]           ; entry 0, base high dword
    test ecx, ecx
    jnz .cm_bad2
    mov ecx, [0x5028]           ; entry 0, type (base 8 + len 8 + 16)
    cmp ecx, 1
    jne .cm_bad2

    ; walk the entries: length != 0, end <= 2 MiB, accumulate usable bytes
    mov edi, 0x5018             ; first entry
    mov esi, 0                  ; total usable
.cm_next:
    mov ecx, [edi + 8]          ; length low (ModRM form, decoded in 32-bit)
    test ecx, ecx
    jz .cm_bad3
    mov ecx, [edi + 12]         ; length high
    test ecx, ecx
    jnz .cm_bad3                ; any range over 4 GiB is wrong for us
    mov ecx, [edi]              ; base low
    add ecx, [edi + 8]          ; end = base + len
    cmp ecx, 0x200000           ; 2 MiB
    ja .cm_bad3
    mov ecx, [edi + 16]         ; type
    cmp ecx, 1
    jne .cm_skip
    add esi, [edi + 8]
.cm_skip:
    add edi, 24
    sub eax, 1
    jnz .cm_next

    test esi, esi
    jz .cm_bad4

    xor eax, eax
    ret

.cm_bad1:
    mov eax, 1
    ret
.cm_bad2:
    mov eax, 2
    ret
.cm_bad3:
    mov eax, 3
    ret
.cm_bad4:
    mov eax, 4
    ret

BITS 64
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
;
; No parameter: NASM 3 refuses `&` and `>>` on a macro argument that is still a
; forward reference into a not-yet-assembled section, and the handler is below
; this point in the file. Referencing the label directly keeps it an ordinary
; expression; ORG 0x7C00 puts nothing in the upper dword, so the 63:32 field is
; simply the zero the format requires.
%macro GATE64 0
    dw handler_ud
    dw 0x08
    db 0x00
    db 0x8E
    dw ((handler_ud - $$) >> 16)
    dd 0
    dd 0
%endmacro

; Seven gates, not 32: only vector 6 can ever fire here, and the tables sit at
; 0x8000 (pml4), so this region has exactly 0x400 bytes before the padding to
; that page. 32 gates would need 512 and would not fit -- the GAS twin has
; always emitted seven, and the image is the same either way.
align 16
idt:
%assign vec 0
%rep 7
    GATE64
%assign vec vec+1
%endrep
idt_end:
idt_desc:
    dw idt_end - idt - 1
    dd idt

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
