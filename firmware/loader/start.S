/*
 * Samsung Galaxy S4 (GT-I9505 / APQ8064) XNU loader entry.
 *
 * Linked at the kernel physical load address the stock Samsung boot.img asks
 * S-Boot/LK for (0x80208000). LK jumps here with the MMU and caches normally
 * off; r0/r1/r2 may hold ATAGS/DTB arguments which we save for diagnostics.
 */
	.syntax unified
	.arm
	.section .text.start, "ax"
	.global _start
_start:
	cpsid	if, #0x13			@ SVC mode, IRQ/FIQ masked

	@ Clear .bss (static driver state).
	ldr	r0, =_bss_start
	ldr	r1, =_bss_end
	mov	r2, #0
1:	cmp	r0, r1
	strlo	r2, [r0], #4
	blo	1b

	ldr	sp, =_stack_top
	ldr	r4, =loader_entry_args
	stmia	r4, {r0-r3}			@ record firmware handoff args
	bl	loader_main

	@ loader_main never returns on success; on failure it triggers recovery.
2:	cpsid	if
	b	2b

	.ltorg

/*
 * v7_flush_dcache_all: clean+invalidate D-cache by set/way.
 * Copied from U-Boot cache_v7_asm.S (Linux 4.4 arch/arm/mm/cache-v7.S),
 * GPL-2.0+.
 */
	.global v7_flush_dcache_all
v7_flush_dcache_all:
	stmfd	sp!, {r4-r5, r7, r9-r11, lr}
	dmb
	mrc	p15, 1, r0, c0, c0, 1		@ CLIDR
	mov	r3, r0, lsr #23
	ands	r3, r3, #7 << 1
	beq	finished
start_flush_levels:
	mov	r10, #0
flush_levels:
	add	r2, r10, r10, lsr #1
	mov	r1, r0, lsr r2
	and	r1, r1, #7
	cmp	r1, #2
	blt	skip
	mcr	p15, 2, r10, c0, c0, 0		@ CSSELR
	isb
	mrc	p15, 1, r1, c0, c0, 0		@ CCSIDR
	and	r2, r1, #7
	add	r2, r2, #4
	movw	r4, #0x3ff
	ands	r4, r4, r1, lsr #3
	clz	r5, r4
	movw	r7, #0x7fff
	ands	r7, r7, r1, lsr #13
loop1:
	mov	r9, r7
loop2:
	orr	r11, r10, r4, lsl r5
	orr	r11, r11, r9, lsl r2
	mcr	p15, 0, r11, c7, c14, 2		@ DCISW
	subs	r9, r9, #1
	bge	loop2
	subs	r4, r4, #1
	bge	loop1
skip:
	add	r10, r10, #2
	cmp	r3, r10
	bgt	flush_levels
finished:
	mov	r10, #0
	mcr	p15, 2, r10, c0, c0, 0
	dsb
	isb
	ldmfd	sp!, {r4-r5, r7, r9-r11, lr}
	bx	lr

	.global loader_jump
loader_jump:
	@ r0 = trampoline physical entry
	mov	r4, r0
	bl	v7_flush_dcache_all
	mov	r0, #0
	mcr	p15, 0, r0, c7, c5, 0		@ invalidate I-cache
	dsb
	isb
	mrc	p15, 0, r1, c1, c0, 0		@ SCTLR
	bic	r1, r1, #(1 << 0)		@ MMU off
	bic	r1, r1, #(1 << 1)		@ alignment fault off
	bic	r1, r1, #(1 << 2)		@ D-cache off
	bic	r1, r1, #(1 << 12)		@ I-cache off
	mcr	p15, 0, r1, c1, c0, 0
	dsb
	isb
	@ XNU's physical entry expects interrupts masked.
	cpsid	if, #0x13
	bx	r4

	.bss
	.balign 4
	.global loader_entry_args
loader_entry_args:
	.space 16
