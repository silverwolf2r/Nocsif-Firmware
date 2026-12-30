/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* The int16 FFT on the ESP32-S3's FFT instructions (TRM 1.8.11 to 1.8.14). C models: host_stubs.c (tower/enb/host). */
	.text
	.align	4
	.literal_position

/* 4 butterflies: the sums / 2 to a10; the differences x conj(tw) / 2 (Q14, SAR 15) to a12. Meanwhile loads the next of a, b (q0, q1) and next, from `from`. */
#define BUTTERFLY(tw, next, from, from_step, step, to_step)	ee.fft.r2bf.s16.st.incp q3, q0, q1, a10, 1; ee.fft.cmul.s16.ld.xp next, from, from_step, q5, q3, tw, 0; \
	ee.fft.cmul.s16.ld.xp q0, a8, step, q5, q3, tw, 2; ee.fft.cmul.s16.ld.xp q1, a9, step, q5, q3, tw, 4; ee.fft.cmul.s16.st.xp q3, tw, q5, a12, to_step, 6, 0, 1
/* Of the first stage of 1024 points: its twiddles are the second's and those between them (o). */
#define FIRST(o, next)	ee.vzip.32 q2, o; BUTTERFLY(q2, next, a14, a11, a11, a11); BUTTERFLY(o, q2, a13, a11, a11, a11)

/* void fft_sc16(int16_t *x, int n, const int16_t *w): forward, in place, 1 / n, result in bit-reversed order; n = 256 or 1024, w = fft_table. x: 16-byte aligned,
 * no complex value above 16383, or at least no two whose difference passes 16 bits: it would wrap. Reads 48 bytes past x's end. */
	.global	fft_sc16
	.type	fft_sc16, @function
fft_sc16:
	entry	a1, 16
	ssai	15
	movi	a11, 16
	movi	a7, 1			/* groups */
	slli	a5, a3, 1		/* bytes in half a group */
	addmi	a13, a4, 0x400		/* the table of 512 points */
	bbci	a3, 10, .Lsmall
	mov	a14, a4
	mov	a8, a2
	add	a9, a2, a5
	mov	a10, a2
	mov	a12, a9
	ee.vld.128.ip	q0, a8, 16
	ee.vld.128.ip	q1, a9, 16
	ee.vld.128.ip	q2, a13, 16
	ee.vld.128.ip	q6, a14, 16
	movi	a6, 32
	loopnez	a6, .Lfirst
	FIRST(q6, q7)
	FIRST(q7, q6)
.Lfirst:
	addmi	a13, a4, 0x400
	movi	a7, 2
	srli	a5, a5, 1
	j	.Lstages
.Lsmall:
	addmi	a13, a13, 0x400
.Lstages:
	srli	a6, a5, 5		/* rounds of 8 butterflies in a group */
.Lstage:
	mov	a4, a13
	mov	a15, a7
	mov	a8, a2
.Lgroup:
	add	a9, a8, a5
	mov	a10, a8
	mov	a12, a9
	mov	a13, a4
	ee.vld.128.ip	q0, a8, 16
	ee.vld.128.ip	q1, a9, 16
	ee.vld.128.ip	q2, a13, 16
	loopnez	a6, .Lbutterflies
	BUTTERFLY(q2, q4, a13, a11, a11, a11)
	BUTTERFLY(q4, q2, a13, a11, a11, a11)
.Lbutterflies:
	mov	a8, a12
	addi	a15, a15, -1
	bnez	a15, .Lgroup
	addi	a13, a13, -16
	slli	a7, a7, 1
	srli	a5, a5, 1
	srli	a6, a6, 1
	bnei	a6, 1, .Lstage
	/* Halves of 8: a group a round, the same two vectors of twiddles. */
	movi	a14, 48
	movi	a15, 0
	mov	a8, a2
	addi	a9, a2, 32
	mov	a10, a8
	mov	a12, a9
	ee.vld.128.ip	q0, a8, 16
	ee.vld.128.ip	q1, a9, 16
	ee.vld.128.ip	q2, a13, 16
	ee.vld.128.ip	q4, a13, 16
	loopnez	a7, .Leight
	BUTTERFLY(q2, q6, a2, a15, a14, a11)
	BUTTERFLY(q4, q6, a2, a15, a11, a14)
	addi	a10, a10, 32
.Leight:
	/* Of 4, 2 and 1: 8 points a round, one behind the other. */
	slli	a7, a7, 1
	mov	a8, a2
	mov	a10, a2
	ee.vld.128.ip	q0, a8, 16
	ee.vld.128.ip	q1, a8, 16
	ee.vld.128.ip	q2, a13, 16
	loopnez	a7, .Lfour
	ee.fft.r2bf.s16.st.incp	q3, q0, q1, a10, 1
	ee.fft.cmul.s16.ld.xp	q6, a2, a15, q5, q3, q2, 0
	ee.fft.cmul.s16.ld.xp	q0, a8, a11, q5, q3, q2, 2
	ee.fft.cmul.s16.ld.xp	q1, a8, a11, q5, q3, q2, 4
	ee.fft.cmul.s16.st.xp	q3, q2, q5, a10, a11, 6, 0, 1
.Lfour:
	mov	a8, a2
	mov	a10, a2
	ee.vld.128.ip	q0, a8, 16
	ee.vld.128.ip	q1, a8, 16
	ee.vld.h.64.ip	q2, a13, 0
	loopnez	a7, .Ltwo
	ee.fft.r2bf.s16	q3, q4, q0, q1, 0
	ee.fft.cmul.s16.ld.xp	q0, a8, a11, q5, q3, q2, 4
	ee.fft.cmul.s16.st.xp	q3, q2, q5, a10, a11, 6, 1, 1
	ee.fft.cmul.s16.ld.xp	q1, a8, a11, q5, q4, q2, 4
	ee.fft.cmul.s16.st.xp	q4, q2, q5, a10, a11, 6, 1, 1
.Ltwo:
	/* Every halving so far rounded down, which adds up above 0 Hz: 1 (- q6) more before the last. */
	mov	a8, a2
	ee.vld.128.ip	q0, a8, 16
	ee.vld.128.ip	q1, a8, 16
	ee.vldbc.32.ip	q2, a13, 0
	ee.vcmp.eq.s16	q6, q6, q6
	loopnez	a7, .Lone
	ee.vsubs.s16	q0, q0, q6
	ee.vsubs.s16	q1, q1, q6
	ee.fft.r2bf.s16	q3, q4, q0, q1, 1
	ee.fft.cmul.s16.ld.xp	q0, a8, a11, q5, q3, q2, 4
	ee.fft.cmul.s16.st.xp	q3, q2, q5, a2, a11, 6, 2, 1
	ee.fft.cmul.s16.ld.xp	q1, a8, a11, q5, q4, q2, 4
	ee.fft.cmul.s16.st.xp	q4, q2, q5, a2, a11, 6, 2, 1
.Lone:
	retw

/* void fft_halves(int16_t *x, int vectors): sums / 2 of x and what lies `vectors` behind, there the differences (not halved). */
	.align	4
	.global	fft_halves
	.type	fft_halves, @function
fft_halves:
	entry	a1, 16
	slli	a4, a3, 4
	add	a4, a2, a4
	mov	a5, a2
	loopnez	a3, .Lhalves
	ee.vld.128.ip	q0, a5, 16
	ee.vld.128.ip	q1, a4, 0
	ee.fft.r2bf.s16.st.incp	q3, q0, q1, a2, 1
	ee.vst.128.ip	q3, a4, 16
.Lhalves:
	retw

#define ONE(to, from, lane, at)	ee.ldxq.32 to, from, a6, lane, at
#define EIGHT(from)	ONE(q0, from, 0, 0); ONE(q0, from, 1, 1); ONE(q0, from, 2, 2); ONE(q0, from, 3, 3); \
	ONE(q1, from, 0, 4); ONE(q1, from, 1, 5); ONE(q1, from, 2, 6); ONE(q1, from, 3, 7); ee.vst.128.ip q0, a3, 16; ee.vst.128.ip q1, a3, 16

/* void fft1024_tones(const int16_t *x, int16_t *out, int rows, const uint16_t rev5[32]): bins 0 to 32 rows - 1 of a 1024 point fft_sc16(), in their order.
 * out, rev5 (32 x the 5-bit reversal of each place): 16-byte aligned. */
	.align	4
	.global	fft1024_tones
	.type	fft1024_tones, @function
fft1024_tones:
	entry	a1, 16
	mov	a6, a5
	ee.vld.128.ip	q4, a6, 16
	ee.vld.128.ip	q5, a6, 16
	ee.vld.128.ip	q6, a6, 16
	ee.vld.128.ip	q7, a6, 16
	loopnez	a4, .Lrow
	l16ui	a6, a5, 0
	addi	a5, a5, 2
	srli	a6, a6, 3
	add	a6, a2, a6
	EIGHT(q4)
	EIGHT(q5)
	EIGHT(q6)
	EIGHT(q7)
.Lrow:
	retw

#define SWAP(op, a, b)	op a, q2, a2, 0, 0; op a, q2, a2, 1, 1; op a, q2, a2, 2, 2; op a, q2, a2, 3, 3; op b, q2, a2, 0, 4; op b, q2, a2, 1, 5; op b, q2, a2, 2, 6; op b, q2, a2, 3, 7

/* void fft_order(int16_t *x, int n, int bits): fft_sc16()'s result into the bins' order. EE.BITREV gives the larger of a place and its reversal, so that every
 * pair changes places once. */
	.align	4
	.global	fft_order
	.type	fft_order, @function
fft_order:
	entry	a1, 16
	wur.fft_bit_width	a4
	srli	a3, a3, 3
	movi	a6, 0
	mov	a5, a2
	mov	a7, a2
	loopnez	a3, .Lorder
	ee.vld.128.ip	q0, a5, 16
	ee.vld.128.ip	q1, a5, 16
	ee.bitrev	q2, a6
	SWAP(ee.ldxq.32, q3, q4)
	SWAP(ee.stxq.32, q0, q1)
	ee.vst.128.ip	q3, a7, 16
	ee.vst.128.ip	q4, a7, 16
.Lorder:
	retw

/* void fft_product(int16_t *x, const int16_t *y, int vectors, int sar): x = x conj(y) >> sar, 4 values a vector, both 16-byte aligned; reads 16 bytes past them. */
	.align	4
	.global	fft_product
	.type	fft_product, @function
fft_product:
	entry	a1, 16
	ssr	a5
	mov	a6, a2
	ee.vld.128.ip	q0, a2, 16
	ee.vld.128.ip	q1, a3, 16
	loopnez	a4, .Lproduct
	ee.cmul.s16	q2, q1, q0, 2
	ee.cmul.s16.ld.incp	q0, a2, q2, q1, q0, 3
	ee.vld.128.ip	q1, a3, 16
	ee.vst.128.ip	q2, a6, 16
.Lproduct:
	retw

/* void fft_peak(const int16_t *x, int pairs, int16_t ends[16]): the largest and the smallest of each lane over 2 pairs vectors. x, ends: 16-byte aligned; reads
 * 32 bytes past x's end. */
	.align	4
	.global	fft_peak
	.type	fft_peak, @function
fft_peak:
	entry	a1, 16
	ee.vld.128.ip	q0, a2, 16
	ee.vld.128.ip	q3, a2, 16
	ee.orq	q1, q0, q0
	ee.orq	q2, q0, q0
	loopnez	a3, .Lpeak
	ee.vmin.s16	q2, q2, q0
	ee.vmax.s16.ld.incp	q0, a2, q1, q1, q0
	ee.vmin.s16	q2, q2, q3
	ee.vmax.s16.ld.incp	q3, a2, q1, q1, q3
.Lpeak:
	ee.vst.128.ip	q1, a4, 16
	ee.vst.128.ip	q2, a4, 0
	retw

/* void fft_scale(int16_t *x, int vectors, int factor, int sar): x = x factor >> sar. Reads 16 bytes past x's end. */
	.align	4
	.global	fft_scale
	.type	fft_scale, @function
fft_scale:
	entry	a1, 32
	ssr	a5
	s32i	a4, a1, 0
	ee.vldbc.16.ip	q1, a1, 0
	mov	a6, a2
	ee.vld.128.ip	q0, a2, 16
	loopnez	a3, .Lscale
	ee.vmul.s16.ld.incp	q0, a2, q2, q0, q1
	nop
	ee.vst.128.ip	q2, a6, 16
.Lscale:
	retw
