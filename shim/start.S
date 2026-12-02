/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Minimal ARM64 Linux Image header + position-independent trampoline for NX729J.
 * Receives ABL's patched stock FDT in x0, invokes shim_main(orig_fdt, base)
 * to splice /memory and /chosen/linux,initrd-* into our embedded mainline DTB,
 * then jumps to the uncompressed Linux 6.18.66 Image at base + 0x200000.
 */

.section .text.head, "ax"
.global _start
_start:
	.word	0xfa405a4d		/* MZ + add x13, x18, #0x16 */
	b	shim_entry		/* code1: jump to shim_entry */
	.quad	0x0			/* text_offset */
	.quad	0x02600000		/* image_size (patched by pack script) */
	.quad	0x000000000000000a	/* flags: LE, 4K pages, anywhere */
	.quad	0			/* res2 */
	.quad	0			/* res3 */
	.quad	0			/* res4 */
	.ascii	"ARM\x64"		/* magic */
	.word	0			/* res5 (no PE stub) */

shim_entry:
	/* Mask all interrupts (DAIF) just in case */
	msr	daifset, #0xf

	/* x20 = orig_fdt (from ABL), x19 = runtime base address of _start */
	mov	x20, x0
	adr	x19, _start

	/* Set up 128 KiB stack at [base + 0x10000 .. base + 0x30000) */
	add	x1, x19, #0x30, lsl #12
	mov	sp, x1

	/* x0 = orig_fdt, x1 = base -> returns new_fdt (base + 0x100000) in x0 */
	mov	x0, x20
	mov	x1, x19
	bl	shim_main
	mov	x21, x0

	/* If D-cache (SCTLR_EL1.C, bit 2) is enabled, clean & invalidate new_fdt [base+0x100000, +512K) */
	mrs	x2, sctlr_el1
	tbz	x2, #2, 2f
	mov	x3, x21
	add	x4, x21, #0x80, lsl #12	/* +512 KiB */
1:
	dc	civac, x3
	add	x3, x3, #64
	cmp	x3, x4
	b.lo	1b
2:
	dsb	sy
	isb

	/* Jump to Linux ARM64 Image at base + 0x200000 (guaranteed 2 MiB aligned) */
	mov	x0, x21
	mov	x1, xzr
	mov	x2, xzr
	mov	x3, xzr
	add	x5, x19, #0x200, lsl #12
	br	x5
