/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* wcdma_lean16() for the ESP32-S3: what the C code in wcdma_rx.c does, four samples at a time with the chip's
 * vector instructions. A word is Q in bits 9:0 and I in bits 19:10; a chip is four words, or five when the phase says so.
 *   a2 w   a3 zi   a4 zx   a5 *phase   a6 dc[2]   a7 u[2];   returns the word after the last chip.
 * The vector loads take whole 16-byte lines: up to 7 words beyond a chip's own are read (WCDMA_LEAN_PIECE). */
#ifdef WCDMA_IN_FLASH
	.section .lte_hot.wcdma_lean16, "ax"
#else
	.section .iram1.wcdma_lean16, "ax"
#endif
	.align	4
	.global	wcdma_lean16
	.type	wcdma_lean16, @function

/* What chip c's two bits say: i and q added to or taken from the sums pi and pq, straight or crossed. */
.macro	WAY c, add, sub, pi, pq, i, q
	bbsi	a4, \c, 3f
	bbsi	a3, \c, 2f
	\add	\pi, \pi, \i
	\add	\pq, \pq, \q
	j	9f
2:	\sub	\pi, \pi, \i
	\sub	\pq, \pq, \q
	j	9f
3:	bbsi	a3, \c, 4f
	\sub	\pi, \pi, \q
	\add	\pq, \pq, \i
	j	9f
4:	\add	\pi, \pi, \q
	\sub	\pq, \pq, \i
9:
.endm

/* Chip c. q0 holds the 16-byte line with its first word and a2 points 16 bytes past that word: one more line gives its
 * four words (q6), then I (q2) and Q (q3) of each. A fifth word goes into the scalar sums, less the DC, and the lines
 * begin anew behind it. */
.macro	CHIP c
	addi	a8, a8, -2
	bgez	a8, 5f
	addi	a8, a8, 12
	l32i.n	a15, a2, 0
	slli	a13, a15, 12
	srai	a13, a13, 22
	sext	a14, a15, 9
	sub	a13, a13, a9
	sub	a14, a14, a10
	WAY	\c, add, sub, a11, a12, a13, a14
	ee.vld.128.ip q1, a2, 16
	ee.src.q q6, q0, q1
	addi	a2, a2, -12
	ee.ld.128.usar.ip q0, a2, 16
	j	6f
5:	ee.vld.128.ip q1, a2, 16
	ee.src.q.qup q6, q0, q1
6:	ssai	12
	ee.vsl.32 q2, q6
	ssai	22
	ee.vsl.32 q3, q6
	ee.vsr.32 q2, q2
	ee.vsr.32 q3, q3
	WAY	\c, ee.vadds.s32, ee.vsubs.s32, q4, q5, q2, q3
.endm

/* The four parts of a vector sum added to a scalar one. */
.macro	ACROSS q, to
	ee.movi.32.a \q, a13, 0
	ee.movi.32.a \q, a14, 1
	add.n	\to, \to, a13
	add.n	\to, \to, a14
	ee.movi.32.a \q, a13, 2
	ee.movi.32.a \q, a14, 3
	add.n	\to, \to, a13
	add.n	\to, \to, a14
.endm

wcdma_lean16:
	entry	a1, 32
	l32i.n	a8, a5, 0
	l32i.n	a9, a6, 0
	l32i.n	a10, a6, 4
	movi.n	a11, 0
	movi.n	a12, 0
	ee.zero.q q4
	ee.zero.q q5
	ee.ld.128.usar.ip q0, a2, 16
	.irp	c, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15
	CHIP	\c
	.endr
	addi	a2, a2, -16
	ACROSS	q4, a11
	ACROSS	q5, a12
	s32i.n	a11, a7, 0
	s32i.n	a12, a7, 4
	s32i.n	a8, a5, 0
	retw.n
	.size	wcdma_lean16, . - wcdma_lean16
