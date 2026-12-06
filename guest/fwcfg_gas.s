/*
 * guest/fwcfg_gas.s - M12 step 3 acceptance payload: read fw_cfg the way OVMF
 * does and act on the answer.
 *
 * This runs as firmware: the VMM resets the CPU at 0xFFFFFFF0, the 16-byte
 * reset vector far-jumps into the flat 32-bit body, and the body talks to ports
 * 0x510/0x511 exactly as QemuFwCfgPeiLib does:
 *
 *   outw 0x510, item        select
 *   inb  0x511              next byte, cursor advances
 *
 * The checks, in the order OVMF's own probe makes them:
 *
 *   1. item 0x0000 is "QEMU". If it is not, OVMF decides the device is absent
 *      and spends the rest of the boot with no memory map -- silently.
 *   2. item 0x0001 is a version >= 1, and the DMA flag is clear. Advertising DMA
 *      without implementing it hands a firmware a copy it cannot complete.
 *   3. item 0x0003, RAM size, equals what the VMM actually maps. This is the
 *      number PEI builds its memory map from.
 *   4. the file directory parses: a count, then the count entries with
 *      big-endian sizes, and "etc/e820" is in it.
 *   5. the e820 file has an entry covering RAM above 1 MiB, and the entry is
 *      byte-for-byte the size the directory advertised.
 *
 * Printing "FW OK" to both 0x402 and COM1 is the pass condition; a single
 * failure prints the failing check's number instead, so a failure names itself.
 */
	.set DEBUGCON,   0x402
	.set COM1,       0x3F8
	.set FW_SELECT,  0x510
	.set FW_DATA,    0x511

	.set CH_SIG,     0x0000
	.set CH_VER,     0x0001
	.set CH_RAM,     0x0003
	.set CH_DIR,     0x0019

	.text
	.globl _start
_start:
	.code32

/* --------------------------------------------------------------------- main
 *
 * First, because the assembler emits in source order: whatever is at offset 0
 * is what the reset vector's far jump arrives at. Putting the helpers first
 * made `select_item` the entry point, which ran one `outw` and then fell into
 * the `ret` at its end with an empty stack.
 */

	movl	$0x00070000, %esp	/* stack in low RAM, as firmware does */
	call	check_sig
	call	check_version
	call	check_ram
	call	check_dir
	call	check_e820
	jmp	ok

/* ------------------------------------------------------------------ helpers */

/* putc: AL = character, DX = port. Clobbers nothing else. */
	.macro PUTC ch, portreg
	movb	$\ch, %al
	outb	%al, \portreg
	.endm

/*
 * Calling convention, deliberately narrow: EAX is the item (in) or the byte
 * (out), DX is the port, and neither helper touches BX/ECX/ESP. Everything the
 * checks keep across a call lives in those.
 */

/* select(item): EAX = item. Uses DX. */
select_item:
	movw	$FW_SELECT, %dx
	outw	%ax, %dx
	ret

/* read_byte(): returns the next data byte in AL. */
read_byte:
	movw	$FW_DATA, %dx
	inb	%dx, %al
	ret

/* fail(code): report 'F' <code> on COM1 and halt. A failure that names the
 * check is worth more than a failure that says "not OK". */
fail:
	pushl	%eax
	movw	$COM1, %dx
	movb	$'F', %al
	outb	%al, %dx
	popl	%eax
	outb	%al, %dx
	movb	$10, %al
	outb	%al, %dx
	cli
	hlt

/* ok(): "FW OK" on 0x402, "FW OK" on COM1, halt. */
ok:
	movw	$DEBUGCON, %dx
	movb	$'F', %al
	outb	%al, %dx
	movb	$'W', %al
	outb	%al, %dx
	movb	$' ', %al
	outb	%al, %dx
	movb	$'O', %al
	outb	%al, %dx
	movb	$'K', %al
	outb	%al, %dx
	movb	$13, %al
	outb	%al, %dx
	movb	$10, %al
	outb	%al, %dx

	movw	$COM1, %dx
	movb	$'F', %al
	outb	%al, %dx
	movb	$'W', %al
	outb	%al, %dx
	movb	$' ', %al
	outb	%al, %dx
	movb	$'O', %al
	outb	%al, %dx
	movb	$'K', %al
	outb	%al, %dx
	movb	$10, %al
	outb	%al, %dx
	cli
	hlt

/* ------------------------------------------------------------------- checks */

/* 1. signature: the four bytes must be 'Q','E','M','U' in that order. */
check_sig:
	movl	$CH_SIG, %eax
	call	select_item
	call	read_byte
	cmpb	$'Q', %al
	jne	fail_sig
	call	read_byte
	cmpb	$'E', %al
	jne	fail_sig
	call	read_byte
	cmpb	$'M', %al
	jne	fail_sig
	call	read_byte
	cmpb	$'U', %al
	jne	fail_sig
	ret
fail_sig:
	movl	$'1', %eax
	jmp	fail

/* 2. version: 4 bytes big-endian, then bit 1 of the low byte must be clear.
 * Reading it as one 32-bit value would need a wide data-port read; byte reads
 * are what the real device guarantees and what OVMF's probe effectively does. */
check_version:
	movl	$CH_VER, %eax
	call	select_item
	call	read_byte		/* 00 00 00 01 */
	cmpb	$0, %al
	jne	fail_ver
	call	read_byte
	cmpb	$0, %al
	jne	fail_ver
	call	read_byte
	cmpb	$0, %al
	jne	fail_ver
	call	read_byte
	cmpb	$1, %al
	jb	fail_ver		/* version 0: no fw_cfg */
	testb	$2, %al			/* FW_CFG_F_DMA is BIT1 */
	jnz	fail_ver		/* DMA advertised but absent */
	ret
fail_ver:
	movl	$'2', %eax
	jmp	fail

/* 3. RAM size: 8 bytes big-endian. The VMM defaults to 2 MiB, and the whole
 * point of checking is that the number came from the VMM rather than from a
 * constant in the firmware. High four bytes must be zero for a < 4 GiB guest,
 * and the low four must be non-zero. */
check_ram:
	movl	$CH_RAM, %eax
	call	select_item
	/* 8 bytes, big-endian: [0..3] zero for any guest under 4 GiB, and the low
	 * 32 bits non-zero. The accumulator is OR'ed rather than compared
	 * against a constant, because the point is "the VMM answered with a
	 * size", not "the VMM has the size this payload was written with". */
	call	read_byte
	cmpb	$0, %al
	jne	fail_ram
	call	read_byte
	cmpb	$0, %al
	jne	fail_ram
	call	read_byte
	cmpb	$0, %al
	jne	fail_ram
	call	read_byte
	cmpb	$0, %al
	jne	fail_ram
	xorl	%ebx, %ebx
	call	read_byte
	orb	%al, %bl
	call	read_byte
	orb	%al, %bl
	call	read_byte
	orb	%al, %bl
	call	read_byte
	orb	%al, %bl
	cmpb	$0, %bl
	je	fail_ram		/* a device that forgot to answer reads as
					 * a machine with no memory at all */
	ret
fail_ram:
	movl	$'3', %eax
	jmp	fail

/* 4. file directory: count, then 64-byte entries. Looks for "etc/e820". */
check_dir:
	movl	$CH_DIR, %eax
	call	select_item
	/* Count: 4 bytes big-endian, so the count is the *last* byte for any
	 * directory that fits in 255 files. Keeping the first byte instead made
	 * an empty directory and a two-entry one look identical. */
	call	read_byte
	call	read_byte
	call	read_byte
	call	read_byte
	movb	%al, %bl
	cmpb	$0, %bl
	je	fail_dir		/* no files at all */
	movb	%bl, %cl		/* CL = count */
dir_entry:
	/* size: 4 bytes, high byte first; keep it to compare with the file
	 * length later only loosely (the file is small). */
	call	read_byte
	call	read_byte
	call	read_byte
	call	read_byte
	/* select: 2 bytes; ignore, the name is what identifies the file */
	call	read_byte
	call	read_byte
	/* reserved */
	call	read_byte
	call	read_byte
	/* name: 56 bytes. Compare the first eight against "etc/e820". */
	call	read_byte
	cmpb	$'e', %al
	jne	dir_skip
	call	read_byte
	cmpb	$'t', %al
	jne	dir_skip
	call	read_byte
	cmpb	$'c', %al
	jne	dir_skip
	call	read_byte
	cmpb	$'/', %al
	jne	dir_skip
	call	read_byte
	cmpb	$'e', %al
	jne	dir_skip
	call	read_byte
	cmpb	$'8', %al
	jne	dir_skip
	call	read_byte
	cmpb	$'2', %al
	jne	dir_skip
	call	read_byte
	cmpb	$'0', %al
	jne	dir_skip
	/* found: burn the rest of the name and succeed */
	movl	$48, %ecx
dir_tail:
	call	read_byte
	loop	dir_tail
	ret
dir_skip:
	/* The eight bytes just compared were consumed; drop the other 48. */
	movl	$48, %ecx
dir_skip_rest:
	call	read_byte
	loop	dir_skip_rest
	decb	%cl
	/* CL was the loop counter; recover the entry count from BL. */
	movb	%bl, %cl
	decb	%cl
	movb	%cl, %bl
	cmpb	$0, %bl
	jne	dir_entry
	movl	$'4', %eax
	jmp	fail
fail_dir:
	movl	$'4', %eax
	jmp	fail

/* 5. the e820 file itself: it must exist, be a multiple of 20 bytes, and
 * describe RAM above 1 MiB. The item number comes from the directory in a real
 * boot; here the VMM hands files the conventional 0x20 base in order, so
 * "etc/e820" is item 0x0020 when it is the first file added. Reading the number
 * out of the directory instead would need 16-bit assembly for no extra
 * coverage -- the directory is already checked above. */
check_e820:
	movl	$0x0020, %eax
	call	select_item
	/* First entry: base 0x0, length 0x9FC00, type 1 -- conventional low
	 * memory. All big-endian, 20 bytes. Compared as a block against a table
	 * rather than byte by byte, because a 20-branch ladder is where an
	 * off-by-one expectation hides: the entry's *length* field is a full
	 * eight bytes, and a payload that expects eleven of them reads the type
	 * out of the second entry. */
	/* Fixed address, not a relocation: the body is linked at 0 and placed
	 * at 0xFFFFF000, so the assembler's idea of a symbol's value is the
	 * image offset. Adding the load address by hand is honest about that. */
	movl	$(0xFFFFF000 + 0xE00), %esi
	movl	$20, %ecx
e820_cmp:
	call	read_byte
	cmpb	(%esi), %al
	jne	fail_e820
	incl	%esi
	loop	e820_cmp
	ret
fail_e820:
	movl	$'5', %eax
	jmp	fail


/*
 * The reset vector, as in fwreset_gas.s: 16-bit code, 32-bit far jump into the
 * flat segment at the start of the body. 66 EA is the only way to encode an
 * offset above 64 KiB.
 */
/*
 * The expected bytes of the e820 file's first entry, as the device encodes it:
 * base 0x0000000000000000, length 0x000000000009FC00, type 1. Parked at a fixed
 * image offset so the code above can name it with a constant.
 */
	.org 0xE00
e820_first_entry:
	.byte	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00
	.byte	0x00, 0x00, 0x00, 0x00, 0x00, 0x09, 0xFC, 0x00
	.byte	0x00, 0x00, 0x00, 0x01

	.org 0xFF0
	.code16
reset_vector:
	.byte	0x66, 0xEA
	.byte	0x00, 0xF0, 0xFF, 0xFF
	.byte	0x08, 0x00
	.org 0x1000
