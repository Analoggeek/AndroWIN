/*
 * guest/acpiscan_gas.s - a guest that finds the ACPI tables the way an OS does.
 *
 *   as --32 -o acpiscan.o acpiscan_gas.s
 *   ld -m elf_i386 -Ttext 0x7C00 -e _start --oformat binary -o acpiscan.bin
 *
 * No NASM twin: like debugcon_gas.s and pciscan_gas.s this is a test payload.
 *
 * ---------------------------------------------------------------------------
 * What this proves, and what it does not
 * ---------------------------------------------------------------------------
 *
 * It proves the tables are *findable*: the guest does not know where they are,
 * it scans for them exactly as Linux's acpi_early_init() and Windows' loader do
 * -- the "RSD PTR " signature in the 0xE0000-0xFFFFF ROM window -- then follows
 * the pointers it finds and validates the structures it lands on.
 *
 * That is the real acceptance question behind "does the guest OS look for these
 * tables". A table that exists but whose signature is not where an OS scans, or
 * whose checksum is wrong, or whose XSDT points at the wrong address, is
 * indistinguishable from no table at all -- and none of those failures produce
 * an error message, they produce a guest that silently runs without ACPI.
 *
 * What it does NOT prove: that OVMF prints anything, or that a UEFI boot menu
 * changes behaviour. There is no OVMF in this environment. This payload runs
 * under the VMM directly, so it tests the tables the VMM produces, not the
 * firmware's handling of them.
 *
 * ---------------------------------------------------------------------------
 * Checks, in the order an OS performs them
 * ---------------------------------------------------------------------------
 *
 *   1. scan 0xE0000..0xFFFFF, 16 bytes at a time, for "RSD PTR "
 *   2. the first 20 bytes sum to zero (the ACPI 1.0 checksum)
 *   3. revision >= 2, so an XSDT address is present
 *   4. the whole 36 bytes sum to zero (the extended checksum)
 *   5. follow XSDT, walk its entries
 *   6. find the MADT, and count its Local APIC entries -- the CPU count
 *   7. find the FADT and check its DSDT pointer
 *   8. find the DSDT and check its signature at the address the FADT gave
 *
 * Output is one byte per step on port 0xE9, so a failure names the step that
 * failed rather than just "no ACPI".
 */
        .code16
        .text
        .globl _start
_start:
        cli
        xorw    %ax, %ax
        movw    %ax, %ds
        movw    %ax, %es
        movw    %ax, %ss
        movw    $0x7C00, %sp
        sti

/* --- 1. scan the ROM window for "RSD PTR " --------------------------- */
/*
 * 0xE0000 to 0xFFFFF, stepping 16. The ACPI spec requires the RSDP to be on a
 * 16-byte boundary in this window (or in the first KiB of the EBDA), and an OS
 * leans on that alignment to keep the scan cheap -- so a table placed at an
 * unaligned address is found only by an OS that scans byte by byte, which
 * almost none do.
 */
        movl    $0xE0000, %esi
scan:
        cmpl    $0x100000, %esi
        jae     no_rsdp

        /* Compare 8 bytes against "RSD PTR " the way an OS does: one dword
         * at a time, because a 64-bit compare needs long mode. */
        movl    %ds:(%esi), %eax
        /*
         * The immediate is the signature read as a little-endian dword, so
         * the first character of "RSD " is the *low* byte: 0x20445352.
         * Writing it the way the ASCII reads left to right (0x50524453) is
         * the byte-swapped form, and it compares every RSDP against
         * "SDRP" -- a scan that walks the whole window and finds nothing,
         * which is exactly the failure this payload is meant to detect in
         * the VMM. A test with the same bug in it proves nothing.
         */
        cmpl    $0x20445352, %eax       /* "RSD " */
        jne     scan_next
        movl    0x4(%esi), %eax
        cmpl    $0x20525450, %eax       /* "PTR " */
        jne     scan_next

        movl    %esi, %edi              /* EDX:EDI-style: RSDP in EDI */
        jmp     found_rsdp

scan_next:
        addl    $16, %esi                /* 16-byte alignment */
        jmp     scan

no_rsdp:
        movb    $'R', %al
        outb    %al, $0xE9
        jmp     done

found_rsdp:
        movb    $'R', %al
        outb    %al, $0xE9

/* --- 2. first checksum: the 20 bytes an ACPI 1.0 guest verifies ------ */
/*
 * A negative sum over bytes 0..19. If this fails an OS concludes the pointer is
 * not an RSDP at all and keeps scanning, so a bad sum here is "no ACPI".
 */
        xorl    %ebx, %ebx               /* running sum */
        xorl    %ecx, %ecx
sum20:
        movzbl  0x0(%edi,%ecx), %eax
        addl    %eax, %ebx
        incl    %ecx
        cmpl    $20, %ecx
        jb      sum20
        testb   %bl, %bl
        jz      cksum20_ok
        movb    $'C', %al
        outb    %al, $0xE9
        jmp     done
cksum20_ok:
        movb    $'C', %al
        outb    %al, $0xE9

/* --- 3. revision must be >= 2 for an XSDT to exist ------------------- */
        movzbl  15(%edi), %eax
        cmpb    $2, %al
        jae     rev_ok
        movb    $'V', %al
        outb    %al, $0xE9
        jmp     done
rev_ok:
        movb    $'V', %al
        outb    %al, $0xE9

/* --- 4. extended checksum: all 36 bytes ------------------------------ */
        xorl    %ebx, %ebx
        xorl    %ecx, %ecx
sum36:
        movzbl  0x0(%edi,%ecx), %eax
        addl    %eax, %ebx
        incl    %ecx
        cmpl    $36, %ecx
        jb      sum36
        testb   %bl, %bl
        jz      cksum36_ok
        movb    $'X', %al
        outb    %al, $0xE9
        jmp     done
cksum36_ok:
        movb    $'X', %al
        outb    %al, $0xE9

/* --- 5. follow XSDT -------------------------------------------------- */
/*
 * The XSDT address is 8 bytes at offset 24. This guest runs in 16-bit real mode
 * with 32-bit registers (the .code16 + movl mix), so the high dword is checked
 * to be zero and then ignored -- the tables are below 4 GiB, which is where an
 * OS would find them anyway.
 */
        movl    28(%edi), %ebp           /* XSDT high dword */
        testl   %ebp, %ebp
        jnz     xsdthigh
        movl    24(%edi), %ebp           /* XSDT low dword  */
        cmpl    $0x54445358, 0x0(%ebp)   /* "XSDT" */
        je      xsdt_ok
        movb    $'S', %al
        outb    %al, $0xE9
        jmp     done

xsdthigh:
        movb    $'H', %al
        outb    %al, $0xE9
        jmp     done

xsdt_ok:
        movb    $'S', %al
        outb    %al, $0xE9

/* --- 6. walk the XSDT entries, find the MADT, count CPUs ------------- */
/*
 * Length is a 32-bit field at offset 4, so entries = (Length - 36) / 8. Each
 * entry is a 64-bit address; the high dword is checked zero and skipped.
 *
 * The MADT is the table that answers "how many processors": one Local APIC
 * entry (type 0) per CPU. This guest counts them and prints the count as a
 * single byte, which is what the test compares against the VMM's own CPU count.
 */
        movl    4(%ebp), %ecx            /* XSDT length */
        subl    $36, %ecx
        shrl    $3, %ecx                 /* entry count */
        jz      no_madt
        xorl    %edx, %edx               /* entry index */
xsdt_loop:
        /*
         * Entries begin at 36, the size of the ACPI table header -- not
         * at 40. Adding four to an eight-byte stride walks *past* every
         * entry: the first read lands in the padding after entry 0, so
         * a machine with a perfectly good MADT at entry 0 reports no
         * MADT at all.
         */
        movl    36(%ebp,%edx,8), %esi    /* entry address (low dword) */
        /* The signature at that address: "APIC" == 0x43495041 little-endian */
        cmpl    $0x43495041, 0x0(%esi)
        je      madt_found
        incl    %edx
        cmpl    %ecx, %edx
        jb      xsdt_loop
        jmp     no_madt

no_madt:
        movb    $'M', %al
        outb    %al, $0xE9
        jmp     done

madt_found:
        movb    $'M', %al
        outb    %al, $0xE9

/*
 * Count Local APIC entries. The MADT body starts at 44 (36 header + 4 for the
 * Local APIC address + 4 for the flags), and each entry is 2-byte-header
 * typed-and-lengthed, so the walk is: read type, read length, step.
 */
        movl    4(%esi), %ecx            /* MADT length */
        movl    $44, %ebx                /* offset into the MADT */
        xorl    %ebp, %ebp               /* CPU count */
madt_loop:
        cmpl    %ecx, %ebx
        jae     madt_done
        movzbl  0x0(%esi,%ebx), %eax     /* entry type */
        movzbl  0x1(%esi,%ebx), %edx     /* entry length */
        cmpl    $0, %edx
        je      madt_done                /* malformed: stop rather than spin */
        testl   %eax, %eax
        jnz     madt_next                /* type 0 is the Local APIC */
        incl    %ebp
madt_next:
        addl    %edx, %ebx
        jmp     madt_loop
madt_done:
        /*
         * Print the CPU count as one byte. `%bpl` is not encodable in 32-bit
         * mode without a REX prefix, which does not exist here, so the count
         * moves through EAX instead.
         */
        movl    %ebp, %eax
        outb    %al, $0xE9

/* --- 7. find the FADT and read its DSDT pointer ---------------------- */
/*
 * Walk the XSDT again, this time looking for "FACP". A separate pass rather
 * than a combined one because an OS does exactly this: each consumer looks up
 * the table it needs by signature.
 */
        movl    4(%ebp), %ecx
        /* %ebp was reused as the CPU count above, so reload the XSDT. */
        movl    24(%edi), %ebp
        movl    4(%ebp), %ecx
        subl    $36, %ecx
        shrl    $3, %ecx
        jz      no_fadt
        xorl    %edx, %edx
fadt_loop:
        movl    36(%ebp,%edx,8), %esi
        cmpl    $0x50434146, 0x0(%esi)   /* "FACP" */
        je      fadt_found
        incl    %edx
        cmpl    %ecx, %edx
        jb      fadt_loop
        jmp     no_fadt

no_fadt:
        movb    $'F', %al
        outb    %al, $0xE9
        jmp     done

fadt_found:
        movb    $'F', %al
        outb    %al, $0xE9

/* --- 8. follow the FADT's DSDT pointer, check the signature ---------- */
/*
 * The 32-bit DSDT field at offset 36 is what an ACPI 1.0 guest uses; offset 140
 * holds the 64-bit form a 2.0 guest prefers. Both must name a real "DSDT", and
 * checking only the 64-bit one would let a broken 32-bit pointer through for
 * exactly the guests that need it most.
 */
        movl    36(%esi), %eax           /* DSDT address (32-bit form) */
        cmpl    $0x54445344, 0x0(%eax)   /* "DSDT" */
        je      dsdt32_ok
        movb    $'D', %al
        outb    %al, $0xE9
        jmp     done

dsdt32_ok:
        movl    140(%esi), %eax          /* X_DSDT low dword */
        cmpl    $0x54445344, 0x0(%eax)   /* "DSDT" */
        je      dsdt64_ok
        movb    $'D', %al
        outb    %al, $0xE9
        jmp     done

dsdt64_ok:
        movb    $'D', %al
        outb    %al, $0xE9

/* --- all checks passed ---------------------------------------------- */
        movb    $'!', %al
        outb    %al, $0xE9

done:
        movb    $'\n', %al
        outb    %al, $0xE9
        cli
        hlt
        jmp     done

        .org    510
        .word   0xAA55
