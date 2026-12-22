/*
 * APQ8064 timer callbacks for the iPhone4,1 XNU kernelcache.
 *
 * The A5 platform expert calls four tbd_ops callbacks. Original A5 uses the
 * AIC timer as a group-0 FIQ; APQ8064's QGIC2 is driven from the non-secure
 * world, where group-1 interrupts arrive as normal IRQs. We therefore use
 * GPT0 at 0x0200a000 as the event timer (PPI 2 / INTID 18) and run XNU's own
 * decrementer IRQ handler (fleh_decirq, 0x800c6ae0) from jf_irq_entry.
 *
 * Timebase: DGT counter at TMR0 (0x0208a028), clocked at 27 MHz / 4 =
 * 6.75 MHz, extended to 64 bits in software.
 */
	.syntax unified
	.arm
	.text

/*
 * uint64_t jf_get_timebase(_, _, _, cpu_data)  (cpu_data in r3)
 * No stack; may be called from the fast mach_absolute_time trap.
 */
	.global jf_get_timebase
jf_get_timebase:
	ldr	r1, [r3, #0x54]		@ cpu_data->base_timebase_high
	ldr	r2, [r3, #0x50]		@ cpu_data->base_timebase_low
	ldr	r12, =jf_tmr_va
	ldr	r12, [r12]
	ldr	r0, [r12, #0x28]	@ DGT counter low (TMR0 + 0x24 + 4)
	ldr	r12, =jf_tb_state
	ldr	r3, [r12]		@ previous low
	cmp	r0, r3
	ldr	r3, [r12, #4]		@ high word (does not touch flags)
	addlo	r3, r3, #1		@ one wrap (636 s period)
	str	r0, [r12]
	str	r3, [r12, #4]
	adds	r0, r0, r2
	adc	r3, r3, r1
	mov	r1, r3
	bx	lr

/*
 * uint32_t jf_get_decrementer(_, _, _, cpu_data): remaining timebase ticks,
 * clamped to [0, 0x7fffffff]. No stack.
 */
	.global jf_get_decrementer
jf_get_decrementer:
	ldr	r12, =jf_tmr_va
	ldr	r12, [r12]
	ldr	r0, [r12, #0x28]
	ldr	r1, =jf_deadline32
	ldr	r2, [r1]
	subs	r0, r2, r0
	ldr	r1, =0x80000000
	cmp	r0, r1
	movhs	r0, #0
	bx	lr

/*
 * void jf_set_decrementer(uint32_t v, uint32_t b, uint32_t c, cpu_data *cpu)
 * Arms GPT0 to expire after v timebase (6.75 MHz) ticks and pets the WDT.
 * GPT0 runs at 32768 Hz: delta_gpt = v * 32768 / 6750000, computed as
 * (v * 0x013e254f) >> 32 (error < 1 GPT tick, rounded up at small values).
 */
	.global jf_set_decrementer
jf_set_decrementer:
	ldr	r12, =0x7fffffff
	cmp	r0, r12
	movhi	r0, r12
	cmp	r0, #1
	movlo	r0, #1
	cmp	r3, #0
	strne	r0, [r3, #0x70]		@ cpu_data->cpu_decrementer

	@ deadline in DGT ticks, also used by jf_get_decrementer
	ldr	r12, =jf_tmr_va
	ldr	r12, [r12]
	ldr	r1, [r12, #0x28]
	ldr	r2, =jf_deadline32
	add	r1, r1, r0
	str	r1, [r2]
	@ pet the APQ8064 watchdog (TMR0 + 0x38)
	mov	r2, #1
	str	r2, [r12, #0x38]

	@ convert v to GPT0 ticks
	mov	r3, r0
	ldr	r12, =0x013e254f
	umull	r0, r1, r3, r12		@ r1 = high word = GPT delta
	ldr	r2, =jf_gpt_va
	ldr	r2, [r2]
	ldr	r3, [r2, #0x08]		@ GPT0 count (base 0x0200a000)
	cmp	r1, #1
	movlo	r1, #1
	add	r3, r3, r1
	str	r3, [r2, #0x04]		@ GPT0 match
	mov	r3, #1
	str	r3, [r2, #0x0c]		@ GPT0 enable
	bx	lr

/*
 * tbd_ops[0] (FIQ handler). APQ8064's timer arrives as an IRQ, so this only
 * handles a stray FIQ by returning; normal timer ticks go through
 * jf_irq_entry below.
 */
	.global jf_fiq
jf_fiq:
	subs	pc, lr, #4

/*
 * IRQ vector replacement (patched into ExceptionVectorsBase slot 6).
 * Preserves the interrupted r0-r12/lr, peeks GICC_HPPIR:
 *   timer (ID 18) -> EOI, stop GPT0, tail-jump to fleh_decirq (0x800c6ae0)
 *   other IRQ     -> tail-jump to fleh_irq (0x800c68e0)
 *   spurious      -> return from IRQ
 */
	.global jf_irq_entry
jf_irq_entry:
	ldr	sp, =jf_irq_stack_top
	stmdb	sp!, {r0-r12, lr}
	sub	sp, sp, #4
	mrs	r0, spsr
	str	r0, [sp]
	ldr	r12, =jf_irq_dispatch_c
	blx	r12
	mov	r4, r0
	ldr	r0, [sp]
	add	sp, sp, #4
	ldmia	sp!, {r0-r12, lr}
	cmp	r4, #1
	beq	1f
	cmp	r4, #2
	beq	2f
	ldr	pc, =0x800c68e0		@ fleh_irq
1:	ldr	pc, =0x800c6ae0		@ fleh_decirq
2:	subs	pc, lr, #4

	.ltorg

	.bss
	.balign 16
	.global jf_irq_stack
jf_irq_stack:
	.space 1024
	.global jf_irq_stack_top
jf_irq_stack_top = jf_irq_stack + 1024
