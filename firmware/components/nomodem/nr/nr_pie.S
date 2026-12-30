/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* One row of the LDPC decoder on the ESP32-S3's vector unit: nr_ldpc_row() of nr_code.c, bit for bit; 16 checks at once. */
	.section .text.nr_ldpc_row, "ax"
	.align 4
	.global nr_ldpc_row
	.type nr_ldpc_row, @function
/* a2: values [edges][stride], a3: messages, the same, a4: edges, a5: vectors of 16, a6: stride in bytes */
nr_ldpc_row:
	entry	a1, 48
	ssai	7
	ee.zero.q	q3
	movi	a8, 96
	s8i	a8, a1, 16
	movi	a8, 127
	s8i	a8, a1, 17
	addi	a9, a1, 16
	addi	a10, a1, 17
	ee.vldbc.8	q7, a9
.Lvec:
	ee.vldbc.8	q0, a10			/* the smallest */
	ee.vldbc.8	q1, a10			/* the second smallest */
	ee.zero.q	q2			/* the product of the signs */
	mov	a11, a2
	mov	a12, a2
	mov	a13, a3
	loopnez	a4, .Lsmallest
	ee.vld.128.xp	q4, a11, a6
	ee.vld.128.xp	q5, a13, a6
	ee.vsubs.s8	q4, q4, q5
	ee.vst.128.xp	q4, a12, a6
	ee.vsubs.s8	q5, q3, q4
	ee.xorq	q2, q2, q4
	ee.vmax.s8	q5, q5, q4
	ee.vmax.s8	q6, q0, q5
	ee.vmin.s8	q0, q0, q5
	ee.vmin.s8	q1, q1, q6
.Lsmallest:
	ee.xorq	q1, q1, q0
	mov	a11, a2
	mov	a12, a2
	mov	a13, a3
	loopnez	a4, .Lupdate
	ee.vld.128.xp	q4, a11, a6
	ee.vsubs.s8	q5, q3, q4
	ee.vmax.s8	q5, q5, q4
	ee.vcmp.eq.s8	q6, q5, q0
	ee.andq	q6, q6, q1
	ee.xorq	q5, q6, q0
	ee.vmul.s8	q5, q5, q7
	ee.xorq	q6, q2, q4
	ee.vcmp.lt.s8	q6, q6, q3
	ee.xorq	q5, q5, q6
	ee.vsubs.s8	q5, q5, q6
	ee.vst.128.xp	q5, a13, a6
	ee.vadds.s8	q4, q4, q5
	ee.vst.128.xp	q4, a12, a6
.Lupdate:
	addi	a2, a2, 16
	addi	a3, a3, 16
	addi	a5, a5, -1
	bnez	a5, .Lvec
	retw.n
	.size nr_ldpc_row, . - nr_ldpc_row

/* void nr_dc_pie(int16_t *x, int vectors, uint32_t iq): iq (I low, Q high) taken from every sample (nr_front.c). */
	.section .text.nr_dc_pie, "ax"
	.align 4
	.global nr_dc_pie
	.type nr_dc_pie, @function
nr_dc_pie:
	entry	a1, 32
	s32i	a4, a1, 0
	ee.vldbc.32	q1, a1
	ee.vld.128.ip	q0, a2, 0
	loopnez	a3, .Ldc_end
	ee.vsubs.s16	q0, q0, q1
	ee.vst.128.ip	q0, a2, 16
	ee.vld.128.ip	q0, a2, 0
.Ldc_end:
	retw.n
	.size nr_dc_pie, . - nr_dc_pie

/* The polar code's steps on n vectors of 8 (nr_code.c has them in C). */
	.section .text.nr_polar, "ax"
	.align 4
	.global nr_polar_f
	.type nr_polar_f, @function
nr_polar_f:
	entry	a1, 32
	slli	a5, a4, 4
	add	a5, a2, a5
	ee.zero.q	q7
	loopnez	a4, .Lf_end
	ee.vld.128.ip	q0, a2, 16
	ee.vld.128.ip	q1, a5, 16
	ee.xorq	q2, q0, q1
	ee.vsubs.s16	q3, q7, q0
	ee.vmax.s16	q0, q0, q3
	ee.vsubs.s16	q3, q7, q1
	ee.vmax.s16	q1, q1, q3
	ee.vmin.s16	q0, q0, q1
	ee.vcmp.lt.s16	q2, q2, q7
	ee.xorq	q0, q0, q2
	ee.vsubs.s16	q0, q0, q2
	ee.vst.128.ip	q0, a3, 16
.Lf_end:
	retw.n
	.size nr_polar_f, . - nr_polar_f

	.align 4
	.global nr_polar_g
	.type nr_polar_g, @function
nr_polar_g:
	entry	a1, 32
	slli	a6, a4, 4
	add	a6, a2, a6
	loopnez	a4, .Lg_end
	ee.vld.128.ip	q0, a2, 16
	ee.vld.128.ip	q1, a5, 16
	ee.vld.128.ip	q2, a6, 16
	ee.xorq	q0, q0, q1
	ee.vsubs.s16	q0, q0, q1
	ee.vadds.s16	q0, q0, q2
	ee.vst.128.ip	q0, a3, 16
.Lg_end:
	retw.n
	.size nr_polar_g, . - nr_polar_g

	.align 4
	.global nr_polar_x
	.type nr_polar_x, @function
nr_polar_x:
	entry	a1, 32
	slli	a4, a3, 4
	add	a4, a2, a4
	ee.vld.128.ip	q0, a2, 0
	loopnez	a3, .Lx_end
	ee.vld.128.ip	q1, a4, 16
	ee.xorq	q0, q0, q1
	ee.vst.128.ip	q0, a2, 16
	ee.vld.128.ip	q0, a2, 0
.Lx_end:
	retw.n
	.size nr_polar_x, . - nr_polar_x

/* void nr_carrier_pie(const uint32_t *x, uint32_t *words, int n, const int16_t fine[8]) (nr_ul.c). */
	.section .text.nr_carrier_pie, "ax"
	.align 4
	.global nr_carrier_pie
	.type nr_carrier_pie, @function
nr_carrier_pie:
	entry	a1, 32
	ee.vld.128.ip	q2, a5, 0
	movi	a8, 0x401
	slli	a8, a8, 12		/* 4096 for I, 64 for Q: x 64 >> 6 below puts them side by side */
	ee.movi.32.q	q5, a8, 0
	ee.movi.32.q	q5, a8, 1
	ee.movi.32.q	q5, a8, 2
	ee.movi.32.q	q5, a8, 3
	movi	a8, 1
	slli	a8, a8, 20
	addi	a8, a8, -1
	ee.movi.32.q	q7, a8, 0
	ee.movi.32.q	q7, a8, 1
	ee.movi.32.q	q7, a8, 2
	ee.movi.32.q	q7, a8, 3
	loopnez	a4, .Lcarrier_end
	ee.vldbc.32.ip	q0, a2, 4
	ssai	21
	ee.cmul.s16	q1, q0, q2, 0
	ee.cmul.s16	q1, q0, q2, 1
	ssai	6
	ee.vmul.s16	q1, q1, q5
	ee.vsr.32	q1, q1
	ee.andq	q1, q1, q7
	ee.vst.128.ip	q1, a3, 16
.Lcarrier_end:
	retw.n
	.size nr_carrier_pie, . - nr_carrier_pie

/* void nr_xor_pie(uint8_t *sum, const uint8_t *from, int vectors): sum ^= from, from at any address (nr_code.c). */
	.section .text.nr_xor_pie, "ax"
	.align 4
	.global nr_xor_pie
	.type nr_xor_pie, @function
nr_xor_pie:
	entry	a1, 32
	mov	a5, a2
	ee.ld.128.usar.ip	q0, a3, 16	/* the first aligned vector, and where from starts in it */
	loopnez	a4, .Lxor_end
	ee.vld.128.ip	q1, a3, 16
	ee.vld.128.ip	q3, a2, 16
	ee.src.q	q2, q0, q1
	ee.xorq	q3, q3, q2
	ee.orq	q0, q1, q1
	ee.vst.128.ip	q3, a5, 16
.Lxor_end:
	retw.n
	.size nr_xor_pie, . - nr_xor_pie
