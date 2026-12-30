/* SPDX-License-Identifier: AGPL-3.0-or-later */
/*
 * Vector kernels of the 20 MHz receiver (PIE). C models in lte20_front.c.
 * void l20_unpack_pie(uint32_t *words, int quads);
 *   4 * quads raw words (16-byte aligned; I 19:10, Q 9:0) become int16 I/Q pairs in place.
 * const int16_t *l20_resamp_pie(const int16_t *x, int16_t *out, const int16_t *coef,
 *                               const int32_t *step, int groups, int down);
 *   40 -> 30.72 MS/s polyphase filter, 4 outputs a group (12 inputs x coefficient vectors in QACC, >> down,
 *   saturated). coef: l20_resamp_groups[g]; step: l20_resamp_step + g. Returns x after the last group.
 */
	.section .text.l20_unpack_pie, "ax"
	.align 4
	.global l20_unpack_pie
	.type l20_unpack_pie, @function
l20_unpack_pie:
	entry	a1, 32
	beqz	a3, .Lunpack_ret
	movi	a4, 1
	slli	a4, a4, 16
	addi	a4, a4, -1		/* 0x0000ffff */
	ee.movi.32.q	q3, a4, 0
	ee.movi.32.q	q3, a4, 1
	ee.movi.32.q	q3, a4, 2
	ee.movi.32.q	q3, a4, 3
	loopnez	a3, .Lunpack_end
	ee.vld.128.ip	q0, a2, 0
	ssai	22
	ee.vsl.32	q1, q0		/* Q at the top */
	ssai	6
	ee.vsr.32	q1, q1		/* Q, sign extended, in bits 31:16 */
	ssai	12
	ee.vsl.32	q2, q0		/* I at the top */
	ssai	22
	ee.vsr.32	q2, q2		/* I, sign extended */
	ee.andq	q2, q2, q3
	ee.orq	q1, q1, q2
	ee.vst.128.ip	q1, a2, 16
.Lunpack_end:
.Lunpack_ret:
	retw.n
	.size l20_unpack_pie, . - l20_unpack_pie

	.macro resamp_pair
	ee.vldbc.32.ip	q0, a2, 4
	ee.vmulas.s16.qacc.ld.ip	q2, a4, 16, q1, q3
	ee.vldbc.32.ip	q1, a2, 4
	ee.vmulas.s16.qacc.ld.ip	q3, a4, 16, q0, q2
	.endm

	.section .text.l20_resamp_pie, "ax"
	.align 4
	.global l20_resamp_pie
	.type l20_resamp_pie, @function
l20_resamp_pie:
	entry	a1, 32
	beqz	a6, .Lresamp_ret
	ee.vld.128.ip	q2, a4, 16	/* coefficients of input 0 */
	loopnez	a6, .Lresamp_end
	ee.zero.qacc
	ee.vldbc.32.ip	q0, a2, 4	/* input 0 */
	ee.vldbc.32.ip	q1, a2, 4	/* input 1 */
	ee.vmulas.s16.qacc.ld.ip	q3, a4, 16, q0, q2	/* input 0; coefficients of 1 */
	resamp_pair			/* loads inputs 2, 3; products 1, 2 */
	resamp_pair			/* 4, 5; 3, 4 */
	resamp_pair			/* 6, 7; 5, 6 */
	resamp_pair			/* 8, 9; 7, 8 */
	resamp_pair			/* 10, 11; 9, 10 */
	l32i	a8, a5, 0		/* 4 * advance - 48 */
	addi	a5, a5, 4
	ee.vmulas.s16.qacc.ld.ip	q2, a4, 16, q1, q3	/* input 11; the next group's first */
	add	a2, a2, a8
	ee.srcmb.s16.qacc	q4, a7, 0
	ee.vst.128.ip	q4, a3, 16
.Lresamp_end:
.Lresamp_ret:
	retw.n
	.size l20_resamp_pie, . - l20_resamp_pie
