/*
 * guest/lm.ld - layout for the GNU as fallback of the long-mode payload.
 *
 * Explicit output addresses instead of assembler padding arithmetic:
 *   .text at 0x7C00  (load address; entry point)
 *   .pg   at 0x8000  (PML4, PDPT, PD -- 4 KiB aligned by construction)
 *
 * ld fills the 0x7C00..0x8000 gap with zeros when writing a flat binary, which
 * is exactly the "pad the image" step the NASM source does by hand. Writing the
 * addresses here also means the page tables cannot drift if the code grows.
 */
SECTIONS
{
	. = 0x7C00;
	.text : { *(.text) *(.rodata) }

	. = 0x8000;
	.pg : { *(.pg) }

	/DISCARD/ : { *(.comment) *(.note*) *(.eh_frame) }
}
