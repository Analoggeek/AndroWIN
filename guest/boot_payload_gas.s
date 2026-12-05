/*
 * guest/boot_payload_gas.s - GNU as fallback for guest/boot_payload.asm.
 *
 *   as --32 -o boot_payload.o boot_payload_gas.s
 *   ld -m elf_i386 -Ttext 0x100200 -e payload --oformat binary \
 *          -o boot_payload.bin boot_payload.o
 *
 * Linked at 0x100200, the address the MBR jumps to: image base 0x100000 plus
 * one 512-byte sector plus the 4-byte 'PAY1' magic the MBR checks and skips.
 */
        .code32
        .text
        .globl payload
payload:
        .long   0x31594150              /* 'PAY1' */

        /* EAX holds the image GPA from the MBR; `movw $0x10, %ax` would keep
         * only its low 16 bits, turning 0x100000 into 0x100010. */
        movl    %eax, %ebp

        movw    $0x10, %ax
        movw    %ax, %ds
        movw    %ax, %es
        movw    %ax, %ss
        movl    $0x9F000, %esp

        movl    $msg_running, %esi
        call    puts

        cmpl    %ebp, 0x5008            /* bootinfo: boot_image_gpa == EBP? */
        jne     fail_gpa
        movl    $msg_gpa, %esi
        call    puts

        movl    %ebp, %edi
        movl    510(%edi), %esi
        andl    $0xFFFF, %esi
        cmpl    $0xAA55, %esi
        jne     fail_sig
        movl    $msg_sig, %esi
        call    puts

        movl    $msg_done, %esi
        call    puts
        hlt
1:      jmp     1b

fail_gpa:
        movl    $msg_bad_gpa, %esi
        jmp     fail
fail_sig:
        movl    $msg_bad_sig, %esi
fail:
        call    puts
        hlt
2:      jmp     2b

puts:
        pushl   %eax
        pushl   %edx
1:      lodsb
        testb   %al, %al
        jz      2f
        movw    $0x3F8, %dx
        outb    %al, %dx
        movw    $0xE9, %dx
        outb    %al, %dx
        jmp     1b
2:      popl    %edx
        popl    %eax
        ret

msg_running: .ascii "boot: payload running\n\0"
msg_gpa:     .ascii "boot: image GPA 0x100000 matches bootinfo\n\0"
msg_sig:     .ascii "boot: staged MBR signature is 0xAA55\n\0"
msg_done:    .ascii "boot: done\n\0"
msg_bad_gpa: .ascii "boot: image GPA mismatch\n\0"
msg_bad_sig: .ascii "boot: staged MBR has no 0x55AA\n\0"
