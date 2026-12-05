/* SPDX-License-Identifier: GPL-2.0 */
	.section .text.boot, "ax"
	.global _start
_start:
	/* Save U-Boot callee-saved registers, x18 (gd_t), lr, sp */
	adr	x9, _uboot_ctx
	stp	x19, x20, [x9, #0]
	stp	x21, x22, [x9, #16]
	stp	x23, x24, [x9, #32]
	stp	x25, x26, [x9, #48]
	stp	x27, x28, [x9, #64]
	stp	x29, x30, [x9, #80]
	mov	x10, sp
	stp	x18, x10, [x9, #96]

	/* Preserve argc/argv in callee-saved registers before zeroing BSS */
	mov	w19, w0
	mov	x20, x1

	/* Switch to BootWeb private stack (64 KiB) */
	adr	x10, _stack_top_ptr
	ldr	x10, [x10]
	mov	sp, x10

	/* Zero BSS (NOTE: _uboot_ctx is in .data, not .bss) */
	adr	x10, _bss_start_ptr
	ldp	x11, x12, [x10]
1:
	cmp	x11, x12
	b.hs	2f
	stp	xzr, xzr, [x11], #16
	b	1b
2:
	mov	w0, w19
	mov	x1, x20
	bl	bootweb_main

	/* Restore U-Boot context including x18 and sp */
	adr	x9, _uboot_ctx
	ldp	x18, x10, [x9, #96]
	mov	sp, x10
	ldp	x19, x20, [x9, #0]
	ldp	x21, x22, [x9, #16]
	ldp	x23, x24, [x9, #32]
	ldp	x25, x26, [x9, #48]
	ldp	x27, x28, [x9, #64]
	ldp	x29, x30, [x9, #80]
	ret

	.align 3
_stack_top_ptr:
	.quad	_stack_top
_bss_start_ptr:
	.quad	__bss_start
	.quad	__bss_end

	.section .data
	.align 4
_uboot_ctx:
	.space	112

	.section .text
	.global dcache_clean_range
dcache_clean_range:
	cbz	x1, 2f
	add	x1, x0, x1
	mrs	x3, ctr_el0
	ubfx	x3, x3, #16, #4
	mov	x2, #4
	lsl	x2, x2, x3
	sub	x3, x2, #1
	bic	x0, x0, x3
1:
	dc	cvac, x0
	add	x0, x0, x2
	cmp	x0, x1
	b.lo	1b
2:
	dsb	sy
	ret

	.global dcache_inval_range
dcache_inval_range:
	cbz	x1, 2f
	add	x1, x0, x1
	mrs	x3, ctr_el0
	ubfx	x3, x3, #16, #4
	mov	x2, #4
	lsl	x2, x2, x3
	sub	x3, x2, #1
	bic	x0, x0, x3
1:
	dc	ivac, x0
	add	x0, x0, x2
	cmp	x0, x1
	b.lo	1b
2:
	dsb	sy
	ret

	.global dcache_clean_inval_range
dcache_clean_inval_range:
	cbz	x1, 2f
	add	x1, x0, x1
	mrs	x3, ctr_el0
	ubfx	x3, x3, #16, #4
	mov	x2, #4
	lsl	x2, x2, x3
	sub	x3, x2, #1
	bic	x0, x0, x3
1:
	dc	civac, x0
	add	x0, x0, x2
	cmp	x0, x1
	b.lo	1b
2:
	dsb	sy
	ret

	.global icache_inval_all
icache_inval_all:
	ic	iallu
	dsb	sy
	isb
	ret

	.global read_cntfrq
read_cntfrq:
	mrs	x0, cntfrq_el0
	ret

	.global read_cntpct
read_cntpct:
	isb
	mrs	x0, cntpct_el0
	ret
