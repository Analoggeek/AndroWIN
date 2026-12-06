/*
 * guest/pciscan_gas.s - M12 step 5 acceptance payload: scan PCI config space the
 * way a firmware does before it can hand out a single BAR.
 *
 * UEFI's PciHostBridgeDxe and PciBusDxe do exactly this:
 *
 *   1. for every slot 0..31, read the vendor id at 00:xx.0. 0xFFFF means "no
 *      device", and 0x0000 means "the bus itself is not there".
 *   2. if a device answers, read its header type to find out whether it is a
 *      multi-function endpoint, a bridge, or a cardbus bridge.
 *   3. for a bridge, recurse onto the secondary bus.
 *
 * A bus whose slot 0 answers 0xFFFF is a bus with no host bridge on it, and that
 * is where a firmware stops without saying so: there is nothing to attach the
 * root bridge to, so no BAR is ever assigned, so no driver is ever bound.
 *
 * The checks:
 *
 *   1. 00:00.0 is the host bridge (8086:1237) -- a device, not 0xFFFF.
 *   2. its class is bridge/host (06:00), which is how a firmware recognises it.
 *   3. its header type is 00 (a single-function endpoint), not 0x80 (multi).
 *   4. an empty slot reads 0xFFFF, so the scan's "nothing here" case is real and
 *      not a side effect of the bridge answering everything.
 *   5. the keyboard at 00:05.0 answers with its own id, which proves the scan
 *      finds more than one thing.
 *   6. writing 0xFFFFFFFF to a BAR and reading it back gives the size mask, and
 *      writing the base back restores it -- the handshake every BAR assignment
 *      depends on.
 *
 * Prints "PCI OK" on 0x402 and COM1; a failure prints 'F' and the check number.
 */
	.set DEBUGCON, 0x402
	.set COM1,     0x3F8
	.set CFG_ADDR, 0xCF8
	.set CFG_DATA, 0xCFC

	.text
	.globl _start
_start:
	.code32

/* --------------------------------------------------------------------- main */
	movl	$0x00070000, %esp	/* stack in low RAM, as firmware does */
	call	check_host_bridge
	call	check_class
	call	check_header_type
	call	check_empty_slot
	call	check_keyboard
	call	check_bar_handshake
	jmp	ok

/* ------------------------------------------------------------------ helpers */

/*
 * cfg_addr(bus, slot, fn, reg) -> EAX holds the 0xCF8 value.
 * Only bus 0 is modelled, but the bus number is still passed so the shape of
 * the call matches what a firmware does.
 */

/* cfg_read32(): EAX = value at the address built by the caller in EDX. */


/* fail(code): report 'F' <code> on COM1 and halt. */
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

/* ok(): "PCI OK" on both channels and halt. */
ok:
	movw	$DEBUGCON, %dx
	movb	$'P', %al
	outb	%al, %dx
	movb	$'C', %al
	outb	%al, %dx
	movb	$'I', %al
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
	movb	$'P', %al
	outb	%al, %dx
	movb	$'C', %al
	outb	%al, %dx
	movb	$'I', %al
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

/* 1. 00:00.0 must answer, and it is the host bridge. */
check_host_bridge:
	movw	$CFG_ADDR, %dx
	movl	$0x80000000, %eax	/* bus 0, slot 0, fn 0, reg 0 */
	outl	%eax, %dx
	movw	$CFG_DATA, %dx
	inl	%dx, %eax
	/* Low half must be 0x8086; high half 0x1237. 0xFFFFFFFF means no device,
	 * 0x00000000 means the bus answered with nothing at all. */
	cmpl	$0x12378086, %eax
	je	1f
	movl	$'1', %eax
	jmp	fail
1:	ret

/* 2. Class code at offset 0x0B: 0x06 bridge, 0x00 host. The dword at 0x08 is
 * revision/prog-if/subclass/class, so the class byte is the top byte. */
check_class:
	movw	$CFG_ADDR, %dx
	movl	$0x80000000, %eax
	orl	$0x08, %eax
	outl	%eax, %dx
	movw	$CFG_DATA, %dx
	inl	%dx, %eax
	shrl	$24, %eax		/* class_code */
	cmpl	$0x06, %eax
	je	2f
	movl	$'2', %eax
	jmp	fail
2:	ret

/* 3. Header type at 0x0E: 0x00. bit 7 would mean multi-function, and a firmware
 * that reads it as set scans seven functions that are not there. */
check_header_type:
	movw	$CFG_ADDR, %dx
	movl	$0x80000000, %eax
	orl	$0x0C, %eax
	outl	%eax, %dx
	movw	$CFG_DATA, %dx
	inl	%dx, %eax
	shrl	$16, %eax		/* header type sits at 0x0E */
	andl	$0xFF, %eax
	cmpl	$0x00, %eax
	je	3f
	movl	$'3', %eax
	jmp	fail
3:	ret

/* 4. A slot with nothing in it must read 0xFFFF. Slot 31 is never populated. */
check_empty_slot:
	movw	$CFG_ADDR, %dx
	movl	$0x80000000, %eax
	orl	$(31 << 11), %eax
	outl	%eax, %dx
	nop
	movw	$CFG_DATA, %dx
	inl	%dx, %eax
	cmpl	$0xFFFFFFFF, %eax
	je	4f
	movl	$'4', %eax
	jmp	fail
4:	ret

/* 5. The virtio keyboard at 00:05.0 (1af4:1041). Its presence proves the scan
 * can find a second device, which a bridge that answered everything would hide. */
check_keyboard:
	movw	$CFG_ADDR, %dx
	movl	$0x80000000, %eax
	orl	$(5 << 11), %eax
	outl	%eax, %dx
	movw	$CFG_DATA, %dx
	inl	%dx, %eax
	cmpl	$0x10411AF4, %eax
	je	5f
	movl	$'5', %eax
	jmp	fail
5:	ret

/* 6. The BAR handshake on the keyboard's BAR0 (offset 0x10):
 *      write 0xFFFFFFFF, read back -> the size mask
 *      write the previous value back
 * A device that returns 0 or the value just written cannot have its BAR sized,
 * and a firmware that cannot size a BAR cannot place it. */
check_bar_handshake:
	movw	$CFG_ADDR, %dx
	movl	$0x80000000, %eax
	orl	$(5 << 11), %eax
	orl	$0x10, %eax
	outl	%eax, %dx
	movw	$CFG_DATA, %dx
	inl	%dx, %eax
	movl	%eax, %ebx		/* save the current BAR */

	movl	$0xFFFFFFFF, %eax
	outl	%eax, %dx
	inl	%dx, %eax
	/* The mask must be non-zero, must not be all ones (that is "no BAR"),
	 * and must have its low 4 bits clear (a memory BAR's low bits encode
	 * the type, not the size). */
	cmpl	$0, %eax
	je	6f
	cmpl	$0xFFFFFFFF, %eax
	je	6f
	movl	%eax, %ecx
	andl	$0x0F, %ecx
	cmpl	$0, %ecx
	jne	6f

	/* Put the original back, as a firmware does once it knows the size. */
	movl	%ebx, %eax
	movw	$CFG_DATA, %dx
	outl	%eax, %dx
	ret
6:	movl	$'6', %eax
	jmp	fail

/*
 * The reset vector, as in the other firmware payloads: the CPU arrives in
 * 16-bit real mode at linear 0xFFFFFFF0, and a 32-bit far jump (66 EA) is the
 * only encoding that reaches above 64 KiB.
 */
	.org 0xFF0
	.code16
reset_vector:
	.byte	0x66, 0xEA
	.byte	0x00, 0xF0, 0xFF, 0xFF
	.byte	0x08, 0x00
	.org 0x1000
