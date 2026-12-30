/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Vector kernel (PIE) of the tail-biting Viterbi decoders: 10 MHz (dl_rar.c) and 20 MHz (lte20_pdcch.c). */
/*
 * void pie_vit_core(int16_t *m, const int16_t *y, int steps, uint8_t *trace, const int16_t *sign,
 *                  int16_t *tmp);
 *   ACS of the 64-state tail-biting code over `steps` (even) steps. m: 64 metrics (aligned, in place);
 *   y: 3 values a step; trace: 64 bytes a step, 0xff where the survivor came from the odd old state (order 0..15,
 *   32..47, 16..31, 48..63); sign: [4][3][8], per butterfly j = 8 k + lane the sign of each received value in the branch
 *   metric of (2 j, input 0); tmp: 96 int16, holds the metrics before the last step on return. C model: dl_rar.c.
 */
/* Butterflies 8 k .. 8 k + 7: old metrics a8, branch metrics a11, new low a9, high a12; decisions to MLO, MHI. */
	.macro vit_bfly MLO, MHI
	ee.vld.128.ip	q0, a11, 16
	ee.vld.128.ip	q1, a8, 16
	ee.vld.128.ip	q2, a8, 16
	ee.vunzip.16	q1, q2		/* q1: even old states, q2: odd */
	ee.vadds.s16	q3, q1, q0
	ee.vsubs.s16	q4, q2, q0
	ee.vcmp.gt.s16	\MLO, q4, q3
	ee.vmax.s16	q3, q3, q4
	ee.vst.128.ip	q3, a9, 16
	ee.vsubs.s16	q1, q1, q0
	ee.vadds.s16	q2, q2, q0
	ee.vcmp.gt.s16	\MHI, q2, q1
	ee.vmax.s16	q1, q1, q2
	ee.vst.128.ip	q1, a12, 16
	.endm

	.macro vit_pair
	vit_bfly q5, q6
	vit_bfly q7, q3
	ee.vunzip.8	q5, q7
	ee.vst.128.ip	q5, a5, 16
	ee.vunzip.8	q6, q3
	ee.vst.128.ip	q6, a5, 16
	.endm

	/* One step from the metrics at IN to those at OUT. */
	.macro vit_step IN, OUT
	ee.vldbc.16.ip	q5, a3, 2
	ee.vldbc.16.ip	q6, a3, 2
	ee.vldbc.16.ip	q7, a3, 2
	mov	a10, a6
	addi	a11, a7, 128
	.rept 4
	ee.vld.128.ip	q0, a10, 16
	ee.vld.128.ip	q1, a10, 16
	ee.vld.128.ip	q2, a10, 16
	ee.vmul.s16	q0, q0, q5
	ee.vmul.s16	q1, q1, q6
	ee.vmul.s16	q2, q2, q7
	ee.vadds.s16	q0, q0, q1
	ee.vadds.s16	q0, q0, q2
	ee.vst.128.ip	q0, a11, 16
	.endr
	addi	a11, a7, 128
	mov	a8, \IN
	mov	a9, \OUT
	addi	a12, \OUT, 64
	vit_pair
	vit_pair
	.endm

	.section .text.pie_vit_core, "ax"
	.align 4
	.global pie_vit_core
	.type pie_vit_core, @function
pie_vit_core:
	entry	a1, 32
	srli	a4, a4, 1
	beqz	a4, .Lvit_ret
	ssai	0
.Lvit_loop:
	vit_step a2, a7
	vit_step a7, a2
	addi	a4, a4, -1
	bnez	a4, .Lvit_far
.Lvit_ret:
	retw.n
.Lvit_far:
	j	.Lvit_loop
	.size pie_vit_core, . - pie_vit_core

/* void pie_vit_pack(const uint32_t steps[8][16], uint32_t trace[16]): the decisions of 8 steps -> a byte a state in natural
 * order, bit t = step t. Both 16-byte aligned. */
	.section .text.pie_vit_pack, "ax"
	.align 4
	.global pie_vit_pack
	.type pie_vit_pack, @function
pie_vit_pack:
	entry	a1, 32
	movi.n	a8, 1
	s8i	a8, a3, 0
	ee.vldbc.8	q7, a3
	ssai	1
	movi	a10, -64
	addmi	a2, a2, 0x100
	addi	a2, a2, 96
	addi	a2, a2, 96		/* step 7 */
	.irp from, 0, 32, 16, 48
	addi	a8, a2, \from
	ee.vld.128.xp	q0, a8, a10
	ee.andq	q0, q0, q7
	.rept 7
	ee.vld.128.xp	q1, a8, a10
	ee.vsl.32	q0, q0
	ee.andq	q1, q1, q7
	ee.orq	q0, q0, q1
	.endr
	ee.vst.128.ip	q0, a3, 16
	.endr
	retw.n
	.size pie_vit_pack, . - pie_vit_pack
