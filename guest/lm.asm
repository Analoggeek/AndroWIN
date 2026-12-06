; guest/lm.asm - milestone 4 payload: real mode -> 32-bit PM -> 64-bit long mode.
;
;   nasm -f bin -o lm.bin lm.asm
;
; WHY THIS IS THE MILESTONE THAT MATTERS
;   Windows 11 never runs in 32-bit mode: once the loader hands off, the kernel
;   expects long mode with paging already on. So "can we get to 64-bit" is the
;   dividing line between a toy and a VMM that can host a real OS.
;
; SEQUENCE (the order is architectural, not stylistic)
;   1. real mode -> 32-bit protected mode (as in pm.asm)
;   2. CR4.PAE = 1              -- long mode requires PAE-style paging
;   3. CR3 = PML4 physical base -- tables are pre-built in this image
;   4. EFER.LME = 1 (MSR 0xC0000080) -- "long mode enable", does nothing alone
;   5. CR0.PG = 1               -- with LME + PAE this activation switches us to
;                                 long mode (compatibility sub-mode for now)
;   6. far jump to a 64-bit code segment (L=1, D=0) -- only now are we in 64-bit
;
;   Steps 4 and 5 cannot be reordered and CR4.PAE must precede both: setting
;   CR0.PG while LME is set but PAE clear is #GP, which is the classic "my VMM
;   triple faults the moment it enables paging" bug.
;
; PAGE TABLES
;   PML4 -> PDPT -> PD, with PD entry 0 a 2 MiB page mapping 0..2 MiB. That
;   identity-maps our 1 MiB of RAM with no page tables (no PT level), which is
;   the smallest correct setup. The tables sit at physical 0x8000/0x9000/0xA000:
;   CR3 and every table entry need 4 KiB alignment, so the image is padded to
;   make (load address + file offset) land on page boundaries. Cheap, and it
;   keeps the guest in charge of its own address space.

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

    ; ---- 1) PAE + page tables ----
    mov eax, cr4
    or eax, 1 << 5          ; CR4.PAE
    mov cr4, eax

    mov eax, pml4           ; physical address of the top-level table
    mov cr3, eax

    ; ---- 2) EFER.LME ----
    mov ecx, 0xC0000080
    rdmsr
    or eax, 1 << 8          ; EFER.LME
    wrmsr

    ; ---- 3) activate: CR0.PG with PE already set ----
    mov eax, cr0
    or eax, (1 << 31) | 1   ; Paging | Protection
    mov cr0, eax

    ; ---- 4) enter a 64-bit code segment ----
    lgdt [gdt64_desc]
    jmp 0x08:lm64

BITS 64
lm64:
    mov ax, 0x10
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov esp, 0x7C00

    ; Operand-size-prefixed immediates, before anything else can go wrong.
    ; A decoder that takes the immediate width from the opcode alone
    ; mis-sizes `66 C7 45 F8 imm16` and `66 81 7D F8 imm16`, consumes its
    ; own successor's bytes, and skips the branch that follows. OVMF's
    ; AmdSev path executes exactly the first of these two bytes before the
    ; call that decides whether SEV-ES is active.
    mov ax, 0x1234
    push rax                            ; scratch slot at -8(%rbp)
    mov rbp, rsp
    db 0x66, 0xC7, 0x45, 0xF8
    dw 0xABCD                           ; movw imm16, -8(%rbp)
    cmp word [rbp - 8], 0xABCD
    jne .bad_imm
    db 0x66, 0x81, 0x7D, 0xF8
    dw 0xABCD                           ; cmpw imm16, -8(%rbp)
    jne .bad_imm
    db 0x81, 0x7D, 0xF8                 ; cmpl imm32, -8(%rbp)
    dd 0x0000ABCD
    jne .bad_imm
    ; `66 ED` is `in ax, dx`, a two-byte instruction. Sizing the operand
    ; from the opcode instead of the 66 prefix asks the host for four
    ; bytes and clobbers the upper half of EAX.
    mov eax, 0xDEADBEEF
    mov dx, 0x3FD                       ; COM1 line status
    db 0x66, 0xED
    test al, al
    jz .bad_imm
    cmp eax, 0xDEAD0000
    jb .bad_imm
    shr eax, 16
    cmp eax, 0xDEAD
    jne .bad_imm
    pop rax
    mov esi, imm_ok
    jmp .say

.bad_imm:
    pop rax
    mov esi, imm_bad

.say:
    mov dx, 0x3F8
.loop:
    lodsb
    test al, al
    jz .done
    out dx, al
    jmp .loop
.done:
    mov esi, msg
.loop2:
    lodsb
    test al, al
    jz .halt
    out dx, al
    jmp .loop2
.halt:
    hlt
    jmp .halt

imm_ok:  db 'long-mode immediates ok', 10, 0
imm_bad: db 'long-mode immediates BROKEN', 10, 0
msg: db 'Hello from 64-bit long mode', 10, 0

; ------------------------------------------------------------------ GDTs
; 32-bit GDT: used while we are still in protected mode (D=1, L=0).
align 8
gdt32_start:
    dq 0x0000000000000000
gdt32_code:                 ; 0x08
    dw 0xFFFF
    dw 0x0000
    db 0x00
    db 0x9A                 ; present, ring 0, code, read/accessed
    db 0xCF                 ; G=1, D=1 (32-bit), limit 19:16=F
    db 0x00
gdt32_data:                 ; 0x10
    dw 0xFFFF
    dw 0x0000
    db 0x00
    db 0x92                 ; present, ring 0, data, read/write
    db 0xCF
    db 0x00
gdt32_end:
gdt32_desc:
    dw gdt32_end - gdt32_start - 1
    dd gdt32_start

; 64-bit GDT: the same selectors, but the code segment has L=1, D=0.
align 8
gdt64_start:
    dq 0x0000000000000000
gdt64_code:                 ; 0x08
    dw 0xFFFF
    dw 0x0000
    db 0x00
    db 0x9A
    db 0xAF                 ; G=1, D=0, L=1 -> long mode code
    db 0x00
gdt64_data:                 ; 0x10 (any writable data descriptor works)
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

; --------------------------------------------------------- page tables
; Physical placement: pad so that (0x7C00 + file offset) is 4 KiB aligned.
times (0x400 - ($ - $$)) db 0

%if ((0x7C00 + ($ - $$)) % 4096) != 0
%error "PML4 would not be page aligned"
%endif
pml4:
    dq 0x9003               ; present | writable -> PDPT at 0x9000
    times 4096 - 8 db 0

%if ((0x7C00 + ($ - $$)) % 4096) != 0
%error "PDPT would not be page aligned"
%endif
pdpt:
    dq 0xA003               ; present | writable -> PD at 0xA000
    times 4096 - 8 db 0

%if ((0x7C00 + ($ - $$)) % 4096) != 0
%error "PD would not be page aligned"
%endif
pd:
    dq 0x0083               ; 2 MiB page at 0: present | writable | PS
    times 4096 - 8 db 0
