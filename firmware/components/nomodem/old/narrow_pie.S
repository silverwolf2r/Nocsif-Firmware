/* SPDX-License-Identifier: AGPL-3.0-or-later */
/*
 * Vector kernels of the 2G filter (PIE), NoModem's bridge_pie.S. C models in narrow.c.
 * void narrow_unpack_pie(const uint32_t *words, int16_t *iq, int quads);
 *   4 * quads raw words (I 19:10, Q 9:0) become int16 I, Q pairs. Both 16-byte aligned.
 * void narrow_rows_pie(const int16_t *iq, const int16_t *taps, int pairs, int shift, int16_t *lanes, int rows, int step);
 *   For each row: 8 lanes, each the sum of 2 * pairs vectors' products, >> shift, saturated; the next row's iq begins step
 *   bytes later. Reads one vector past the end of iq and two past that of taps. All 16-byte aligned, rows > 0.
 */
	.section .lte_hot.narrow_unpack_pie, "ax"
	.align 4
	.global narrow_unpack_pie
	.type narrow_unpack_pie, @function
narrow_unpack_pie:
	entry	a1, 32
	movi	a5, 1
	slli	a5, a5, 16
	addi	a5, a5, -1		/* 0x0000ffff */
	ee.movi.32.q	q3, a5, 0
	ee.movi.32.q	q3, a5, 1
	ee.movi.32.q	q3, a5, 2
	ee.movi.32.q	q3, a5, 3
	loopnez	a4, .Lunpack_end
	ee.vld.128.ip	q0, a2, 16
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
	ee.vst.128.ip	q1, a3, 16
.Lunpack_end:
	retw.n
	.size narrow_unpack_pie, . - narrow_unpack_pie

	.section .lte_hot.narrow_rows_pie, "ax"
	.align 4
	.global narrow_rows_pie
	.type narrow_rows_pie, @function
narrow_rows_pie:
	entry	a1, 32
	l32i.n	a8, a1, 32		/* step */
.Lrow:
	mov.n	a9, a2
	mov.n	a10, a3
	ee.zero.qacc
	ee.vld.128.ip	q0, a9, 16
	ee.vld.128.ip	q1, a10, 16	/* the taps come one vector early: what is multiplied was never loaded just before */
	ee.vld.128.ip	q3, a10, 16
	loopnez	a4, .Lrow_end
	ee.vmulas.s16.qacc.ld.ip	q2, a9, 16, q0, q1
	ee.vld.128.ip	q1, a10, 16
	ee.vmulas.s16.qacc.ld.ip	q0, a9, 16, q2, q3
	ee.vld.128.ip	q3, a10, 16
.Lrow_end:
	ee.srcmb.s16.qacc	q4, a5, 0
	add.n	a2, a2, a8
	addi.n	a7, a7, -1
	ee.vst.128.ip	q4, a6, 16
	bnez	a7, .Lrow
	retw.n
	.size narrow_rows_pie, . - narrow_rows_pie
