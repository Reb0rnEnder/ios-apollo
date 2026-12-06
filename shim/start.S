/*
 * sweet boot shim entry: arm64 Linux Image header so Qualcomm ABL treats
 * us like a kernel. ABL enters at EL1, MMU/D-cache off, x0 = DTB pointer.
 */
	.section .text.head, "ax"
	.globl _head
_head:
	b	_start			/* code0 */
	.long	0			/* code1 */
	.quad	0			/* text_offset */
	.quad	_end			/* image_size (linked at 0) */
	.quad	0xa			/* flags: LE, 4K pages, place anywhere */
	.quad	0			/* res2 */
	.quad	0			/* res3 */
	.quad	0			/* res4 */
	.ascii	"ARM\x64"		/* magic */
	.long	0			/* res5 (PE offset) */

	.text
	.globl _start
_start:
	msr	daifset, #0xf
	mov	x19, x0			/* DTB pointer from ABL */
	msr	spsel, #1
	adr	x1, _stack_top
	mov	sp, x1
	adr	x1, vectors
	msr	vbar_el1, x1
	isb
	/* zero .bss */
	adr	x1, _bss_start
	adr	x2, _bss_end
1:	cmp	x1, x2
	b.hs	2f
	str	xzr, [x1], #8
	b	1b
2:	mov	x0, x19
	bl	shim_main
3:	wfe
	b	3b

/* PSCI CPU_ON target. x0 = context id = cpu index (1..7). */
	.globl secondary_entry
secondary_entry:
	msr	daifset, #0xf
	msr	spsel, #1
	adr	x1, _sec_stacks
	add	x1, x1, x0, lsl #12
	add	x1, x1, #0x1000
	mov	sp, x1
	adr	x1, vectors
	msr	vbar_el1, x1
	isb
	bl	secondary_main
4:	wfe
	b	4b

/*
 * Exception vectors. Each slot stashes x29/x30, loads its slot number
 * and jumps to the common path, which saves x0-x28 and calls
 * exc_handler(slot, regs). IRQs return; everything else ends in the
 * on-screen panic.
 */
.macro vent slot
	.balign	0x80
	stp	x29, x30, [sp, #-16]!
	mov	x29, #\slot
	b	exc_common
.endm

	.balign	0x800
	.globl vectors
vectors:
	vent 0
	vent 1
	vent 2
	vent 3
	vent 4
	vent 5
	vent 6
	vent 7
	vent 8
	vent 9
	vent 10
	vent 11
	vent 12
	vent 13
	vent 14
	vent 15

exc_common:
	sub	sp, sp, #(30 * 8)
	stp	x0, x1, [sp, #0]
	stp	x2, x3, [sp, #16]
	stp	x4, x5, [sp, #32]
	stp	x6, x7, [sp, #48]
	stp	x8, x9, [sp, #64]
	stp	x10, x11, [sp, #80]
	stp	x12, x13, [sp, #96]
	stp	x14, x15, [sp, #112]
	stp	x16, x17, [sp, #128]
	stp	x18, x19, [sp, #144]
	stp	x20, x21, [sp, #160]
	stp	x22, x23, [sp, #176]
	stp	x24, x25, [sp, #192]
	stp	x26, x27, [sp, #208]
	str	x28, [sp, #224]
	mov	x0, x29
	mov	x1, sp
	bl	exc_handler
	ldp	x0, x1, [sp, #0]
	ldp	x2, x3, [sp, #16]
	ldp	x4, x5, [sp, #32]
	ldp	x6, x7, [sp, #48]
	ldp	x8, x9, [sp, #64]
	ldp	x10, x11, [sp, #80]
	ldp	x12, x13, [sp, #96]
	ldp	x14, x15, [sp, #112]
	ldp	x16, x17, [sp, #128]
	ldp	x18, x19, [sp, #144]
	ldp	x20, x21, [sp, #160]
	ldp	x22, x23, [sp, #176]
	ldp	x24, x25, [sp, #192]
	ldp	x26, x27, [sp, #208]
	ldr	x28, [sp, #224]
	add	sp, sp, #(30 * 8)
	ldp	x29, x30, [sp], #16
	eret

/*
 * Android chainload (menu.c): copied to spare memory (0x800 aligned) and run
 * from there, since the kernel goes where this image is. x0 = destination,
 * x1 = source, x2 = length (a multiple of 8), x3 = FDT, x4 = framebuffer
 * address of the progress bar's top line (0 = draw nothing). The bar
 * (pixels BAR_X.., BAR_W wide, BAR_H lines; menu.c draws its outline) fills
 * white over the copy and then the check, a step per MiB; it turns red if the
 * copy differs from its source (stops), magenta on an exception (stops; ESR /
 * FAR / ELR as rows of squares above it, MSB left, white = 1).
 * Its own exception vectors (the shim's are overwritten by the copy). MMU and
 * D-cache stay off; enters the kernel as the arm64 boot protocol asks:
 * x0 = FDT, x1-x3 = 0. Position independent, no stack.
 */
#define BAR_X	140
#define BAR_W	800
#define BAR_H	24

/* fill the bar's first x25 pixels with w16 */
.macro fill
	bl	tramp_fill
.endm

/* one more MiB done: x24 += 1, fill x24 * BAR_W / x23 pixels white */
.macro step
	add	x24, x24, #1
	mov	x25, #BAR_W
	mul	x25, x24, x25
	udiv	x25, x25, x23
	mov	w16, #-1
	fill
.endm

/* a square: x14 = first pixel, x15 = line relative to x4, w16 = colour, x21 = width; 16 lines */
.macro square
	bl	tramp_square
.endm

	.balign	0x800
	.globl chain_tramp, chain_tramp_end
chain_tramp:
	adr	x8, tramp_vectors
	msr	vbar_el1, x8
	isb
	mov	x5, x0
	mov	x6, x1
	mov	x7, x2
	add	x23, x2, #0x100, lsl #12	/* steps: 2 x MiB (copy, then check), rounded up */
	sub	x23, x23, #1
	lsr	x23, x23, #20
	lsl	x23, x23, #1
	cbnz	x23, 9f
	mov	x23, #1
9:	mov	x24, #0
10:	mov	x12, #0x20000		/* 8-byte words in 1 MiB */
11:	cbz	x2, 12f
	ldr	x8, [x1], #8
	str	x8, [x0], #8
	sub	x2, x2, #8
	subs	x12, x12, #1
	b.ne	11b
	step
	b	10b
12:	dsb	sy
	/* check: every word of the destination equals the source */
	mov	x0, x5
	mov	x1, x6
	mov	x2, x7
20:	mov	x12, #0x20000
21:	cbz	x2, 23f
	ldr	x8, [x0], #8
	ldr	x9, [x1], #8
	sub	x2, x2, #8
	cmp	x8, x9
	b.ne	22f
	subs	x12, x12, #1
	b.ne	21b
	step
	b	20b
22:	mov	x25, #BAR_W		/* red: stop */
	movz	w16, #0x0000
	movk	w16, #0xffd0, lsl #16
	fill
24:	wfe
	b	24b
23:	mov	x25, #BAR_W
	mov	w16, #-1
	fill
	dsb	sy
	ic	iallu
	dsb	sy
	isb
	mov	x0, x3
	mov	x1, xzr
	mov	x2, xzr
	mov	x3, xzr
	br	x5

tramp_fill:
	cbz	x4, 63f
	cbz	x25, 63f
	mov	x18, #0
61:	cmp	x18, #BAR_H
	b.ge	63f
	mov	x20, #4320
	mul	x19, x18, x20
	add	x19, x19, x4
	add	x19, x19, #(BAR_X * 4)
	mov	x20, x25
62:	str	w16, [x19], #4
	subs	x20, x20, #1
	b.ne	62b
	add	x18, x18, #1
	b	61b
63:	ret

tramp_square:
	cbz	x4, 33f
	mov	x18, #0
31:	cmp	x18, #16
	b.ge	33f
	add	x19, x15, x18
	mov	x20, #4320
	mul	x19, x19, x20
	add	x19, x19, x14, lsl #2
	add	x19, x19, x4
	mov	x20, x21
32:	str	w16, [x19], #4
	subs	x20, x20, #1
	b.ne	32b
	add	x18, x18, #1
	b	31b
33:	ret

/* x11 = value, x12 = bits, x15 = line: squares, MSB first; x30 saved in x22 */
tramp_bits:
	mov	x22, x30
	mov	x17, #0
41:	cmp	x17, x12
	b.ge	43f
	sub	x13, x12, x17
	sub	x13, x13, #1
	lsr	x13, x11, x13
	movz	w16, #0x4040
	movk	w16, #0xff40, lsl #16	/* grey = 0 */
	tbz	x13, #0, 42f
	mov	w16, #-1		/* white = 1 */
42:	mov	x14, #24
	mul	x14, x17, x14
	add	x14, x14, #24
	mov	x21, #18
	square
	add	x17, x17, #1
	b	41b
43:	mov	x30, x22
	ret

tramp_exc:
	mov	x25, #BAR_W		/* magenta */
	movz	w16, #0x00c0
	movk	w16, #0xffc0, lsl #16
	fill
	mrs	x11, esr_el1
	mov	x12, #32
	mov	x15, #-100
	bl	tramp_bits
	mrs	x11, far_el1
	mov	x12, #40
	mov	x15, #-76
	bl	tramp_bits
	mrs	x11, elr_el1
	mov	x12, #40
	mov	x15, #-52
	bl	tramp_bits
51:	wfe
	b	51b

.macro tvent
	.balign	0x80
	b	tramp_exc
.endm
	.balign	0x800
tramp_vectors:
	tvent
	tvent
	tvent
	tvent
	tvent
	tvent
	tvent
	tvent
	tvent
	tvent
	tvent
	tvent
	tvent
	tvent
	tvent
	tvent
	.balign	8
chain_tramp_end:
