/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* ESP32-S3 PIE kernels of the turbo decoder: contracts in turbo.h. In flash (the loops fit the cache). */

	.section .text.turbo_pie, "ax"

/* 13 instructions a step. The branch weights q1 + q3: x broadcast times q7 (+-256), y (int8, zipped above zeros:
 * y << 8) times q6 (+-1), both >> 8. */
	.align 4
	.global turbo_beta_core
	.type turbo_beta_core, @function
turbo_beta_core:
	entry	a1, 32
	addi	a8, a2, 16
	ee.vld.128.ip	q7, a8, 16
	ee.vld.128.ip	q6, a8, 64
	ee.vld.128.ip	q0, a8, 0
	l32i	a5, a2, 112		/* bw */
	l32i	a3, a2, 116		/* x */
	l32i	a4, a2, 120		/* y */
	l32i	a6, a2, 124		/* n */
	movi	a9, -2
	movi	a10, -1
	ssai	8
	loopnez	a6, .Lbeta_end
	ee.vldbc.16.xp	q1, a3, a9
	ee.vldbc.8.xp	q2, a4, a10
	ee.zero.q	q3
	ee.vmul.s16	q1, q1, q7
	ee.vzip.8	q3, q2
	ee.orq	q2, q0, q0
	ee.vmul.s16	q3, q3, q6
	ee.vzip.16	q0, q2		/* b0 b0 b1 b1 b2 b2 b3 b3, b4 .. */
	ee.vadds.s16	q1, q1, q3
	ee.vadds.s16	q0, q0, q1
	ee.vsubs.s16	q2, q2, q1
	ee.vmax.s16	q0, q0, q2
	ee.vst.128.ip	q0, a5, -16
.Lbeta_end:
	retw.n
	.size turbo_beta_core, . - turbo_beta_core

/* 40 instructions a step. */
	.align 4
	.global turbo_alpha_core
	.type turbo_alpha_core, @function
turbo_alpha_core:
	entry	a1, 32
	addi	a8, a2, 48
	ee.vld.128.ip	q7, a8, 16
	ee.vld.128.ip	q6, a8, 16
	ee.vld.128.ip	q5, a8, 0
	ee.vld.128.ip	q0, a2, 0
	ee.vldbc.16.ip	q1, a2, 0
	l32i	a5, a2, 112		/* bw */
	l32i	a3, a2, 116		/* x */
	l32i	a4, a2, 120		/* y */
	l32i	a6, a2, 124		/* n */
	l32i	a7, a2, 128		/* out */
	l32i	a8, a2, 132		/* j */
	l32i	a9, a2, 136		/* step */
	l32i	a10, a2, 140		/* delta */
	l32i	a11, a2, 144		/* K */
	movi	a14, 2
	movi	a15, 1
	ssai	8
	ee.vsubs.s16	q0, q0, q1
	loopnez	a6, .Lalpha_end
	ee.vldbc.16.xp	q1, a3, a14
	ee.vldbc.8.xp	q2, a4, a15
	ee.zero.q	q3
	ee.vmul.s16	q1, q1, q7
	ee.vzip.8	q3, q2
	ee.orq	q2, q0, q0
	ee.vmul.s16	q3, q3, q6
	ee.vunzip.16	q0, q2		/* a0 a2 a4 a6 a0 a2 a4 a6, a1 .. */
	ee.vadds.s16	q1, q1, q3
	ee.vadds.s16	q3, q0, q1	/* the two branches into each state */
	ee.vsubs.s16	q2, q2, q1
	ee.vld.128.ip	q4, a5, 16	/* beta */
	ee.vmax.s16	q0, q3, q2
	ee.vadds.s16	q3, q3, q4
	ee.vadds.s16	q2, q2, q4
	ee.xorq	q1, q3, q2		/* swap where q3 is the bit 0 branch */
	ee.andq	q1, q1, q5
	ee.xorq	q3, q3, q1		/* bit 1 */
	ee.xorq	q2, q2, q1		/* bit 0 */
	ee.vzip.16	q2, q3		/* pairs (bit 0, bit 1): the maximum of the 8 */
	ee.vmax.s16	q2, q2, q3
	ee.orq	q3, q2, q2
	ee.vzip.32	q2, q3
	ee.vmax.s16	q2, q2, q3
	ee.orq	q3, q2, q2
	ee.vzip.32	q2, q3
	ee.vmax.s16	q2, q2, q3
	ee.movi.32.a	q2, a12, 0
	srai	a13, a12, 16
	sext	a12, a12, 15
	sub	a12, a13, a12
	srai	a12, a12, 1
	addx2	a13, a8, a7
	s16i	a12, a13, 0
	add	a8, a8, a9		/* j += step, step += delta, mod K */
	sub	a12, a8, a11
	movgez	a8, a12, a12
	add	a9, a9, a10
	sub	a12, a9, a11
	movgez	a9, a12, a12
.Lalpha_end:
	ee.vst.128.ip	q0, a2, 0
	s32i	a8, a2, 132
	s32i	a9, a2, 136
	retw.n
	.size turbo_alpha_core, . - turbo_alpha_core
