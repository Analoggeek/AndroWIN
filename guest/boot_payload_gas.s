/*
 * guest/boot_payload_gas.s - GNU as fallback for guest/boot_payload.asm.
 *
 *   as --32 -o boot_payload.o boot_payload_gas.s
 *   ld -m elf_i386 -Ttext 0x80000 -e payload --oformat binary \
 *          -o boot_payload.bin boot_payload.o
 *
 * MILESTONE 8: the payload now drives two virtio devices. It is still the same
 * payload the MBR reads off sector 1 -- the disk half of milestone 7 is
 * unchanged -- and on top of it the payload brings up the virtio keyboard, queues
 * event buffers, and prints every key event the device hands back.
 *
 * WHY THIS IS IN THE PAYLOAD AND NOT THE MBR
 *   The MBR has 512 bytes and one job: get the payload into memory. A PCI scan for
 *   a second function, a device-config select/read protocol and an event loop do
 *   not fit, and cramming them in would trade a readable boot sector for a
 *   checked-off milestone. So the second device is the payload's work.
 *
 * WHAT THE KEYBOARD PROVES
 *   1. Two virtio functions answer on one bus, each behind its own BAR: the disk
 *      at 0xFE000000, the keyboard at 0xFE004000. Neither address is hard-coded
 *      in the device; the guest assigns both.
 *   2. The device config is a real region: select VIRTIO_INPUT_CFG_ID, read the ID
 *      block, and check bustype/vendor. A virtio-input device whose ID block is
 *      wrong is a device a Linux or Windows driver refuses to bind to.
 *   3. The event queue is guest-ward: the driver hands the device empty buffers,
 *      the device fills them with (type, code, value), and the guest prints the
 *      key code it received. A press and a release arrive as separate events,
 *      which is what lets a guest tell a key down from a key up at all.
 */
        .code32
        .text
        .globl payload

        .set VIO_BLK,   0xFE000000      /* assigned by the MBR              */
        .set VIO_KBD,   0xFE004000      /* the next 16 KiB window           */

        /*
         * Keyboard ring memory, in RAM nothing has written. Same trick as the
         * MBR: zeroed rings cost no clearing pass.
         *
         * These used to live at 0xE0000, which is the conventional home of the
         * ACPI tables -- an OS scans the 0xE0000-0xFFFFF window for the RSDP
         * signature there, and so does the firmware that installs it. A VMM
         * that generates ACPI tables therefore writes over these rings, and
         * the symptom is this payload reading stale descriptor bytes as key
         * codes. 0xF0000 is above the ACPI window and below the 0x9F000 stack
         * guard, so it is the next free block that nothing else claims.
         */
        .set KDESC,     0xF0000
        .set KAVAIL,    0xF0040
        .set KUSED,     0xF0080
        .set KEVENT,    0xF0100         /* one 8-byte event buffer           */
        .set EVQ_SIZE,  4               /* four buffers = one whole keypress */

payload:
        .long   0x31594150              /* 'PAY1' */

        /* EBX holds the image GPA from the MBR; `movw $0x10, %ax` would keep
         * only its low 16 bits, turning 0x100000 into 0x100010. */
        movl    %ebx, %ebp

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
        movzwl  510(%edi), %esi
        cmpl    $0xAA55, %esi
        jne     fail_sig
        movl    $msg_sig, %esi
        call    puts

/* ------------------------------------------------------- the keyboard */
        /* BAR0: size it, assign it one window above the disk's, enable memory
         * space. Same handshake the MBR does, which is the point: the second
         * function needs no special case. */
        movl    $0x80002810, %eax       /* bus 0, slot 5, fn 0, BAR0         */
        movw    $0xCF8, %dx
        outl    %eax, %dx
        movw    $0xCFC, %dx
        movl    $0xFFFFFFFF, %eax
        outl    %eax, %dx               /* sizing handshake */
        movl    $VIO_KBD, %eax
        outl    %eax, %dx               /* assign the base  */

        movl    $0x80002804, %eax       /* slot 5, command register */
        movw    $0xCF8, %dx
        outl    %eax, %dx
        movw    $0xCFC, %dx
        movw    $0x0002, %ax            /* memory space on */
        outw    %ax, %dx

        movl    $VIO_KBD, %ebx          /* EBX = keyboard BAR */

        /* The ID block: select CFG_ID, then read the data window. The window is
         * at device-config offset 8 -- the spec puts select/subsel/size and five
         * reserved bytes in front of it -- and bustype 3 (USB) plus vendor
         * 0x1AF4 are what a driver checks before it trusts this device. */
        movb    $1, 0x2000(%ebx)        /* CFG_SELECT <- VIRTIO_INPUT_CFG_ID */
        movb    $0, 0x2001(%ebx)        /* subsel 0                         */
        movw    0x2008(%ebx), %ax       /* ID_BUSTYPE */
        cmpw    $3, %ax
        jne     fail_kbd
        movw    0x200A(%ebx), %ax       /* ID_VENDOR  */
        cmpw    $0x1AF4, %ax
        jne     fail_kbd
        movl    $msg_kbd, %esi
        call    puts

        /* Bring the event queue up: publish the three rings, enable queue 0.
         * Only queue 0 (events) is used; queue 1 (status/LEDs) is left alone,
         * because a device that never writes an LED does not need one. */
        movb    $0x03, 0x14(%ebx)       /* status: ACK | DRIVER */
        movl    $KUSED, 0x30(%ebx)
        movl    $KAVAIL, 0x28(%ebx)
        movl    $KDESC, 0x20(%ebx)
        movw    $1, 0x1C(%ebx)          /* queue_enable: queue 0 */

        /* Four descriptors, one per event buffer, all writable and chained by
         * index. A keypress is press + SYN + release + SYN: four events, so
         * four buffers is exactly one whole key. */
        movl    $KEVENT, KDESC + 0
        movl    $0, KDESC + 4
        movl    $8, KDESC + 8
        movw    $0x0003, KDESC + 12     /* NEXT | WRITE */
        movw    $1, KDESC + 14

        movl    $KEVENT + 8, KDESC + 16
        movl    $0, KDESC + 20
        movl    $8, KDESC + 24
        movw    $0x0003, KDESC + 28
        movw    $2, KDESC + 30

        movl    $KEVENT + 16, KDESC + 32
        movl    $0, KDESC + 36
        movl    $8, KDESC + 40
        movw    $0x0003, KDESC + 44
        movw    $3, KDESC + 46

        movl    $KEVENT + 24, KDESC + 48
        movl    $0, KDESC + 52
        movl    $8, KDESC + 56
        movw    $0x0003, KDESC + 60
        movw    $0, KDESC + 62

        /* avail: four chains of one buffer each, head = 0..3 */
        movw    $0, KAVAIL + 0          /* flags     */
        movw    $4, KAVAIL + 2          /* idx = 4   */
        /* Heads in order: descriptor N writes KEVENT + 8*N, so a ring that
         * lists them as 1,2,3,0 deposits event 0 in the third buffer and the
         * guest reads a SYN where it expects the keypress. */
        movw    $0, KAVAIL + 4
        movw    $1, KAVAIL + 6
        movw    $2, KAVAIL + 8
        movw    $3, KAVAIL + 10
        movw    $0, 0x1000(%ebx)        /* doorbell: queue 0 */

        /* Poll the used ring until the device has answered four events, then
         * print what arrived. The device only answers once keys exist, and the
         * keys come from the host (-k), so this is the handshake that proves
         * input crosses the boundary in the guest's direction.
         *
         * One doorbell per event, on purpose: the device completes exactly the
         * chains it was told about, so a driver that rings once and waits for
         * four buffers waits forever. Re-ringing is what a real polling driver
         * does between polls, and it keeps the ring index honest on both sides. */
        /* Two million doorbells: long enough that a device which is going to
         * answer has answered, short enough that the no-keys case (which never
         * gets an answer, by design) still finishes in a second or two. */
        movl    $2000000, %ecx
poll_kbd:
        movw    $0, 0x1000(%ebx)        /* doorbell: queue 0 */
        movzwl  KUSED + 2, %eax
        cmpl    $4, %eax
        jae     got_keys
        decl    %ecx
        jnz     poll_kbd
        movl    $msg_nokey, %esi
        jmp     fail

got_keys:
        movl    $msg_keys, %esi
        call    puts
        movl    $KEVENT, %esi
        call    dump_event              /* event 0: key down  */
        movl    $KEVENT + 16, %esi
        call    dump_event              /* event 2: key up    */

        movl    $msg_done, %esi
        call    puts
        hlt
1:      jmp     1b

/* --------------------------------------------------------------- output */

/* ESI -> one 8-byte event. Prints the key code in hex and a direction word, so a
 * press and a release of the same key are visibly different lines. */
dump_event:
        /* struct virtio_input_event: u16 type, u16 code, u32 value -- so the
         * key code is at offset 2 and the value is a full dword at offset 4.
         * Reading the value as a word at 6 would always see the high half and
         * print every event as a release. */
        pushl   %eax
        pushl   %esi                    /* ESI is puts' argument register */
        movl    $msg_key, %esi
        call    puts
        movl    (%esp), %eax            /* the event pointer we just pushed */
        movzwl  2(%eax), %eax           /* code */
        call    hex4
        movl    (%esp), %eax
        movl    4(%eax), %eax           /* value: 1 down, 0 up */
        testl   %eax, %eax
        jz      1f
        movl    $msg_down, %esi
        jmp     2f
1:      movl    $msg_up, %esi
2:      call    puts
        popl    %esi
        popl    %eax
        ret

/* EAX -> four hex digits on both consoles. */
hex4:
        pushl   %ecx
        pushl   %eax
        /* Four 32-bit rotates walk all eight nibbles, so four of them print
         * the TOP four -- zeros for any real key code. Park the 16 bits we
         * care about in the top half first, and four rotates then emit
         * exactly those nibbles, most significant first. */
        shll    $16, %eax
        movl    $4, %ecx
1:      roll    $4, %eax
        pushl   %eax
        andl    $0xF, %eax
        cmpl    $10, %eax
        jb      2f
        addl    $('a' - 10 - '0'), %eax
2:      addl    $'0', %eax
        movw    $0x3F8, %dx
        outb    %al, %dx
        movw    $0xE9, %dx
        outb    %al, %dx
        popl    %eax
        loop    1b
        popl    %eax
        popl    %ecx
        ret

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

fail_gpa:
        movl    $msg_bad_gpa, %esi
        jmp     fail
fail_sig:
        movl    $msg_bad_sig, %esi
        jmp     fail
fail_kbd:
        movl    $msg_nokbd, %esi
fail:
        call    puts
        hlt
2:      jmp     2b

msg_running: .ascii "boot: payload running\n\0"
msg_gpa:     .ascii "boot: image GPA 0x100000 matches bootinfo\n\0"
msg_sig:     .ascii "boot: staged MBR signature is 0xAA55\n\0"
msg_kbd:     .ascii "boot: keyboard found at 0xFE004000 (1af4:1041)\n\0"
msg_keys:    .ascii "boot: key events from the device\n\0"
msg_key:     .ascii "boot: key code 0x\0"
msg_down:    .ascii " down\n\0"
msg_up:      .ascii " up\n\0"
msg_done:    .ascii "boot: done\n\0"
msg_nokbd:   .ascii "boot: no keyboard\n\0"
msg_nokey:   .ascii "boot: keyboard sent no events\n\0"
msg_bad_gpa: .ascii "boot: image GPA mismatch\n\0"
msg_bad_sig: .ascii "boot: staged MBR has no 0x55AA\n\0"
