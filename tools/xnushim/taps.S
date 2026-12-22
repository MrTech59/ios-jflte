/*
 * Taps: kernel function entries replaced by "ldr.w pc, [pc]" jump here.
 * We feed every console character to jf_putc (RAM log + MDP4 framebuffer
 * console) and replay the displaced bytes before continuing.
 */
	.syntax unified
	.arm
	.text

	.global jf_tap_conslog
jf_tap_conslog:			@ conslog_putc(char): every printf character
	push	{r0-r5, r12, lr}
	bl	jf_putc
	pop	{r0-r5, r12, lr}
	push	{r4, r5, r7, lr}	@ displaced: push {r4, r5, r7, lr}
	add	r7, sp, #8		@            add r7, sp, #0x8
	movw	r5, #0xde9e		@            movw r5, #0xde9e
	ldr	pc, =0x800287c5		@ continue (Thumb)
	.ltorg

	.global jf_cons_putc
jf_cons_putc:			@ replaces pe_serial serial_putc(unit, line, c)
	push	{r0-r3, r12, lr}
	mov	r0, r2
	bl	jf_putc
	pop	{r0-r3, r12, pc}
	.ltorg
