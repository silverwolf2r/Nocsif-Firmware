/* SPDX-License-Identifier: AGPL-3.0-or-later */
/*
 * void pie_power_core(const int16_t *x, unsigned n4, unsigned sar, int16_t max_out[8]);
 *   Lane maxima over n4 vectors of x * conj(x) >> sar (I^2 + Q^2 in the I lanes). x, max_out 16-byte aligned.
 * void pie_rotate_core(const struct pie_rotate_job *job);
 *   job: +0 x, +4 nblk, +8 tail, +12 coarse, +16 fine, +20 sar (struct pie_rotate_job).
 *   P = coarse[b] * fine[i] >> 15; x = x * P >> sar. 8 instructions per 4 samples.
 * Both clobber q0..q7 and SAR. The caller enables the vector unit.
 */

	.section .text.pie_rotate, "ax"
	.align 4
	.global pie_power_core
	.type pie_power_core, @function
pie_power_core:
	entry	a1, 32
	wsr.sar	a4
	ee.zero.q	q1
	loopnez	a3, .Lpow_end
	ee.vld.128.ip	q0, a2, 16
	ee.cmul.s16	q2, q0, q0, 2
	ee.cmul.s16	q2, q0, q0, 3
	ee.vmax.s16	q1, q1, q2
.Lpow_end:
	ee.vst.128.ip	q1, a5, 0
	retw.n
	.size pie_power_core, . - pie_power_core

/* One vector: P = q4 * fine >> 15, x = x * P >> a8. */
	.macro	rotv fine
	ssai	15
	ee.cmul.s16	q5, q4, \fine, 0
	ee.cmul.s16	q5, q4, \fine, 1
	ee.vld.128.ip	q6, a3, 16
	wsr.sar	a8
	ee.cmul.s16	q6, q6, q5, 0
	ee.cmul.s16	q6, q6, q5, 1
	ee.vst.128.ip	q6, a9, 16
	.endm

	.align 4
	.global pie_rotate_core
	.type pie_rotate_core, @function
pie_rotate_core:
	entry	a1, 32
	l32i	a3, a2, 0		/* x, loads */
	l32i	a4, a2, 4		/* nblk */
	l32i	a5, a2, 8		/* tail */
	l32i	a6, a2, 12		/* coarse */
	l32i	a7, a2, 16		/* fine */
	l32i	a8, a2, 20		/* sar */
	mov	a9, a3			/* stores */
	ee.vld.128.ip	q0, a7, 16
	ee.vld.128.ip	q1, a7, 16
	ee.vld.128.ip	q2, a7, 16
	ee.vld.128.ip	q3, a7, 16
	loopnez	a4, .Lrot_blocks
	ee.vldbc.32.ip	q4, a6, 4
	rotv	q0
	rotv	q1
	rotv	q2
	rotv	q3
.Lrot_blocks:
	beqz	a5, .Lrot_ret
	ee.vldbc.32.ip	q4, a6, 4
	rotv	q0
	addi	a5, a5, -1
	beqz	a5, .Lrot_ret
	rotv	q1
	addi	a5, a5, -1
	beqz	a5, .Lrot_ret
	rotv	q2
.Lrot_ret:
	retw.n
	.size pie_rotate_core, . - pie_rotate_core
