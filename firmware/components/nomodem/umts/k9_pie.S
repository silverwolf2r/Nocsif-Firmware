/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* void k9_acs2_pie(struct k9_job *): see wcdma.c. Made by gen_k9.py. */
	.section .text.k9_acs2_pie, "ax"
	.align 4
	.global k9_acs2_pie
	.type k9_acs2_pie, @function
k9_acs2_pie:
	entry a1, 32
	l32i a3, a2, 0
	l32i a4, a2, 4
	l32i a5, a2, 8
	l32i a6, a2, 12
	l32i a13, a2, 16
	l32i a2, a2, 20
	beqz a4, .Lk92_ret
	addmi a7, a6, 512
	addmi a14, a6, 1024
	addi a14, a14, 16
	s32i a2, a14, 8
	movi a9, 0
	ssai 0
	ee.zero.accx
	ee.vld.128.ip q7, a13, 16
.Lk92_step:
	l8ui a8, a3, 0
	l8ui a15, a3, 1
	addi a3, a3, 2
	sext a8, a8, 7
	s16i a8, a14, 0
	ee.vldbc.16 q0, a14
	sext a15, a15, 7
	s16i a15, a14, 0
	ee.vldbc.16 q1, a14
	ee.vld.128.ip q2, a13, 16
	ee.vld.128.ip q3, a13, -16
	mov a10, a6
	ee.vmul.s16 q0, q0, q2
	ee.vmul.s16 q1, q1, q3
	addmi a11, a6, 256
	mov a12, a7
	ee.vadds.s16 q5, q1, q0
	ee.vsubs.s16 q6, q1, q0
	ee.vld.128.ip q0, a10, 16
	ee.vld.128.ip q1, a11, 16
	/* old states 0.. and 128.., class +0 */
	ee.vadds.s16 q2, q0, q5
	ee.vsubs.s16 q3, q1, q5
	ee.vmax.s16 q3, q2, q3
	ee.vcmp.gt.s16 q2, q3, q2
	ee.vmulas.s16.accx.ld.ip q4, a10, 16, q2, q7
	ee.vsubs.s16 q2, q0, q5
	ee.vadds.s16 q1, q1, q5
	ee.vmax.s16 q0, q2, q1
	ee.vcmp.gt.s16 q2, q0, q2
	ee.vadds.s16 q2, q2, q2
	ee.vmulas.s16.accx.ld.ip q1, a11, 16, q2, q7
	ee.vzip.16 q3, q0
	ee.srs.accx a8, a9, 0
	ee.zero.accx
	s16i a8, a5, 0
	/* old states 8.. and 136.., class +1 */
	ee.vadds.s16.st.incp q3, a12, q2, q4, q6
	ee.vsubs.s16.st.incp q0, a12, q3, q1, q6
	ee.vmax.s16 q3, q2, q3
	ee.vcmp.gt.s16 q2, q3, q2
	ee.vmulas.s16.accx.ld.ip q0, a10, 16, q2, q7
	ee.vsubs.s16 q2, q4, q6
	ee.vadds.s16 q1, q1, q6
	ee.vmax.s16 q4, q2, q1
	ee.vcmp.gt.s16 q2, q4, q2
	ee.vadds.s16 q2, q2, q2
	ee.vmulas.s16.accx.ld.ip q1, a11, 16, q2, q7
	ee.vzip.16 q3, q4
	ee.srs.accx a8, a9, 0
	ee.zero.accx
	s16i a8, a5, 2
	/* old states 16.. and 144.., class -1 */
	ee.vsubs.s16.st.incp q3, a12, q2, q0, q6
	ee.vadds.s16.st.incp q4, a12, q3, q1, q6
	ee.vmax.s16 q3, q2, q3
	ee.vcmp.gt.s16 q2, q3, q2
	ee.vmulas.s16.accx.ld.ip q4, a10, 16, q2, q7
	ee.vadds.s16 q2, q0, q6
	ee.vsubs.s16 q1, q1, q6
	ee.vmax.s16 q0, q2, q1
	ee.vcmp.gt.s16 q2, q0, q2
	ee.vadds.s16 q2, q2, q2
	ee.vmulas.s16.accx.ld.ip q1, a11, 16, q2, q7
	ee.vzip.16 q3, q0
	ee.srs.accx a8, a9, 0
	ee.zero.accx
	s16i a8, a5, 4
	/* old states 24.. and 152.., class -0 */
	ee.vsubs.s16.st.incp q3, a12, q2, q4, q5
	ee.vadds.s16.st.incp q0, a12, q3, q1, q5
	ee.vmax.s16 q3, q2, q3
	ee.vcmp.gt.s16 q2, q3, q2
	ee.vmulas.s16.accx.ld.ip q0, a10, 16, q2, q7
	ee.vadds.s16 q2, q4, q5
	ee.vsubs.s16 q1, q1, q5
	ee.vmax.s16 q4, q2, q1
	ee.vcmp.gt.s16 q2, q4, q2
	ee.vadds.s16 q2, q2, q2
	ee.vmulas.s16.accx.ld.ip q1, a11, 16, q2, q7
	ee.vzip.16 q3, q4
	ee.srs.accx a8, a9, 0
	ee.zero.accx
	s16i a8, a5, 6
	/* old states 32.. and 160.., class +0 */
	ee.vadds.s16.st.incp q3, a12, q2, q0, q5
	ee.vsubs.s16.st.incp q4, a12, q3, q1, q5
	ee.vmax.s16 q3, q2, q3
	ee.vcmp.gt.s16 q2, q3, q2
	ee.vmulas.s16.accx.ld.ip q4, a10, 16, q2, q7
	ee.vsubs.s16 q2, q0, q5
	ee.vadds.s16 q1, q1, q5
	ee.vmax.s16 q0, q2, q1
	ee.vcmp.gt.s16 q2, q0, q2
	ee.vadds.s16 q2, q2, q2
	ee.vmulas.s16.accx.ld.ip q1, a11, 16, q2, q7
	ee.vzip.16 q3, q0
	ee.srs.accx a8, a9, 0
	ee.zero.accx
	s16i a8, a5, 8
	/* old states 40.. and 168.., class +1 */
	ee.vadds.s16.st.incp q3, a12, q2, q4, q6
	ee.vsubs.s16.st.incp q0, a12, q3, q1, q6
	ee.vmax.s16 q3, q2, q3
	ee.vcmp.gt.s16 q2, q3, q2
	ee.vmulas.s16.accx.ld.ip q0, a10, 16, q2, q7
	ee.vsubs.s16 q2, q4, q6
	ee.vadds.s16 q1, q1, q6
	ee.vmax.s16 q4, q2, q1
	ee.vcmp.gt.s16 q2, q4, q2
	ee.vadds.s16 q2, q2, q2
	ee.vmulas.s16.accx.ld.ip q1, a11, 16, q2, q7
	ee.vzip.16 q3, q4
	ee.srs.accx a8, a9, 0
	ee.zero.accx
	s16i a8, a5, 10
	/* old states 48.. and 176.., class -1 */
	ee.vsubs.s16.st.incp q3, a12, q2, q0, q6
	ee.vadds.s16.st.incp q4, a12, q3, q1, q6
	ee.vmax.s16 q3, q2, q3
	ee.vcmp.gt.s16 q2, q3, q2
	ee.vmulas.s16.accx.ld.ip q4, a10, 16, q2, q7
	ee.vadds.s16 q2, q0, q6
	ee.vsubs.s16 q1, q1, q6
	ee.vmax.s16 q0, q2, q1
	ee.vcmp.gt.s16 q2, q0, q2
	ee.vadds.s16 q2, q2, q2
	ee.vmulas.s16.accx.ld.ip q1, a11, 16, q2, q7
	ee.vzip.16 q3, q0
	ee.srs.accx a8, a9, 0
	ee.zero.accx
	s16i a8, a5, 12
	/* old states 56.. and 184.., class -0 */
	ee.vsubs.s16.st.incp q3, a12, q2, q4, q5
	ee.vadds.s16.st.incp q0, a12, q3, q1, q5
	ee.vmax.s16 q3, q2, q3
	ee.vcmp.gt.s16 q2, q3, q2
	ee.vmulas.s16.accx.ld.ip q0, a10, 16, q2, q7
	ee.vadds.s16 q2, q4, q5
	ee.vsubs.s16 q1, q1, q5
	ee.vmax.s16 q4, q2, q1
	ee.vcmp.gt.s16 q2, q4, q2
	ee.vadds.s16 q2, q2, q2
	ee.vmulas.s16.accx.ld.ip q1, a11, 16, q2, q7
	ee.vzip.16 q3, q4
	ee.srs.accx a8, a9, 0
	ee.zero.accx
	s16i a8, a5, 14
	/* old states 64.. and 192.., class -1 */
	ee.vsubs.s16.st.incp q3, a12, q2, q0, q6
	ee.vadds.s16.st.incp q4, a12, q3, q1, q6
	ee.vmax.s16 q3, q2, q3
	ee.vcmp.gt.s16 q2, q3, q2
	ee.vmulas.s16.accx.ld.ip q4, a10, 16, q2, q7
	ee.vadds.s16 q2, q0, q6
	ee.vsubs.s16 q1, q1, q6
	ee.vmax.s16 q0, q2, q1
	ee.vcmp.gt.s16 q2, q0, q2
	ee.vadds.s16 q2, q2, q2
	ee.vmulas.s16.accx.ld.ip q1, a11, 16, q2, q7
	ee.vzip.16 q3, q0
	ee.srs.accx a8, a9, 0
	ee.zero.accx
	s16i a8, a5, 16
	/* old states 72.. and 200.., class -0 */
	ee.vsubs.s16.st.incp q3, a12, q2, q4, q5
	ee.vadds.s16.st.incp q0, a12, q3, q1, q5
	ee.vmax.s16 q3, q2, q3
	ee.vcmp.gt.s16 q2, q3, q2
	ee.vmulas.s16.accx.ld.ip q0, a10, 16, q2, q7
	ee.vadds.s16 q2, q4, q5
	ee.vsubs.s16 q1, q1, q5
	ee.vmax.s16 q4, q2, q1
	ee.vcmp.gt.s16 q2, q4, q2
	ee.vadds.s16 q2, q2, q2
	ee.vmulas.s16.accx.ld.ip q1, a11, 16, q2, q7
	ee.vzip.16 q3, q4
	ee.srs.accx a8, a9, 0
	ee.zero.accx
	s16i a8, a5, 18
	/* old states 80.. and 208.., class +0 */
	ee.vadds.s16.st.incp q3, a12, q2, q0, q5
	ee.vsubs.s16.st.incp q4, a12, q3, q1, q5
	ee.vmax.s16 q3, q2, q3
	ee.vcmp.gt.s16 q2, q3, q2
	ee.vmulas.s16.accx.ld.ip q4, a10, 16, q2, q7
	ee.vsubs.s16 q2, q0, q5
	ee.vadds.s16 q1, q1, q5
	ee.vmax.s16 q0, q2, q1
	ee.vcmp.gt.s16 q2, q0, q2
	ee.vadds.s16 q2, q2, q2
	ee.vmulas.s16.accx.ld.ip q1, a11, 16, q2, q7
	ee.vzip.16 q3, q0
	ee.srs.accx a8, a9, 0
	ee.zero.accx
	s16i a8, a5, 20
	/* old states 88.. and 216.., class +1 */
	ee.vadds.s16.st.incp q3, a12, q2, q4, q6
	ee.vsubs.s16.st.incp q0, a12, q3, q1, q6
	ee.vmax.s16 q3, q2, q3
	ee.vcmp.gt.s16 q2, q3, q2
	ee.vmulas.s16.accx.ld.ip q0, a10, 16, q2, q7
	ee.vsubs.s16 q2, q4, q6
	ee.vadds.s16 q1, q1, q6
	ee.vmax.s16 q4, q2, q1
	ee.vcmp.gt.s16 q2, q4, q2
	ee.vadds.s16 q2, q2, q2
	ee.vmulas.s16.accx.ld.ip q1, a11, 16, q2, q7
	ee.vzip.16 q3, q4
	ee.srs.accx a8, a9, 0
	ee.zero.accx
	s16i a8, a5, 22
	/* old states 96.. and 224.., class -1 */
	ee.vsubs.s16.st.incp q3, a12, q2, q0, q6
	ee.vadds.s16.st.incp q4, a12, q3, q1, q6
	ee.vmax.s16 q3, q2, q3
	ee.vcmp.gt.s16 q2, q3, q2
	ee.vmulas.s16.accx.ld.ip q4, a10, 16, q2, q7
	ee.vadds.s16 q2, q0, q6
	ee.vsubs.s16 q1, q1, q6
	ee.vmax.s16 q0, q2, q1
	ee.vcmp.gt.s16 q2, q0, q2
	ee.vadds.s16 q2, q2, q2
	ee.vmulas.s16.accx.ld.ip q1, a11, 16, q2, q7
	ee.vzip.16 q3, q0
	ee.srs.accx a8, a9, 0
	ee.zero.accx
	s16i a8, a5, 24
	/* old states 104.. and 232.., class -0 */
	ee.vsubs.s16.st.incp q3, a12, q2, q4, q5
	ee.vadds.s16.st.incp q0, a12, q3, q1, q5
	ee.vmax.s16 q3, q2, q3
	ee.vcmp.gt.s16 q2, q3, q2
	ee.vmulas.s16.accx.ld.ip q0, a10, 16, q2, q7
	ee.vadds.s16 q2, q4, q5
	ee.vsubs.s16 q1, q1, q5
	ee.vmax.s16 q4, q2, q1
	ee.vcmp.gt.s16 q2, q4, q2
	ee.vadds.s16 q2, q2, q2
	ee.vmulas.s16.accx.ld.ip q1, a11, 16, q2, q7
	ee.vzip.16 q3, q4
	ee.srs.accx a8, a9, 0
	ee.zero.accx
	s16i a8, a5, 26
	/* old states 112.. and 240.., class +0 */
	ee.vadds.s16.st.incp q3, a12, q2, q0, q5
	ee.vsubs.s16.st.incp q4, a12, q3, q1, q5
	ee.vmax.s16 q3, q2, q3
	ee.vcmp.gt.s16 q2, q3, q2
	ee.vmulas.s16.accx.ld.ip q4, a10, 16, q2, q7
	ee.vsubs.s16 q2, q0, q5
	ee.vadds.s16 q1, q1, q5
	ee.vmax.s16 q0, q2, q1
	ee.vcmp.gt.s16 q2, q0, q2
	ee.vadds.s16 q2, q2, q2
	ee.vmulas.s16.accx.ld.ip q1, a11, 16, q2, q7
	ee.vzip.16 q3, q0
	ee.srs.accx a8, a9, 0
	ee.zero.accx
	s16i a8, a5, 28
	/* old states 120.. and 248.., class +1 */
	ee.vadds.s16.st.incp q3, a12, q2, q4, q6
	ee.vsubs.s16.st.incp q0, a12, q3, q1, q6
	ee.vmax.s16 q3, q2, q3
	ee.vcmp.gt.s16 q2, q3, q2
	ee.vmulas.s16.accx q2, q7
	ee.vsubs.s16 q2, q4, q6
	ee.vadds.s16 q1, q1, q6
	ee.vmax.s16 q4, q2, q1
	ee.vcmp.gt.s16 q2, q4, q2
	ee.vadds.s16 q2, q2, q2
	ee.vmulas.s16.accx q2, q7
	ee.vzip.16 q3, q4
	ee.srs.accx a8, a9, 0
	ee.zero.accx
	s16i a8, a5, 30
	ee.vst.128.ip q3, a12, 16
	ee.vst.128.ip q4, a12, 16
	mov a8, a6
	mov a6, a7
	mov a7, a8
	addi a5, a5, 32
	addi a2, a2, -1
	beqz a2, .Lk92_norm
.Lk92_next:
	addi a4, a4, -1
	bnez a4, .Lk92_step
.Lk92_ret:
	retw.n
.Lk92_norm:
	l32i a2, a14, 8
	ee.vldbc.16 q4, a6
	mov a10, a6
	mov a12, a6
	movi a8, 16
	ee.vld.128.ip q0, a10, 16
	loopnez a8, .Lk92_normend
	ee.vsubs.s16.ld.incp q1, a10, q2, q0, q4
	ee.vst.128.ip q2, a12, 16
	ee.vsubs.s16.ld.incp q0, a10, q3, q1, q4
	ee.vst.128.ip q3, a12, 16
.Lk92_normend:
	j .Lk92_next
	.size k9_acs2_pie, . - k9_acs2_pie

/* void k9_acs3_pie(struct k9_job *): see wcdma.c. Made by gen_k9.py. */
	.section .text.k9_acs3_pie, "ax"
	.align 4
	.global k9_acs3_pie
	.type k9_acs3_pie, @function
k9_acs3_pie:
	entry a1, 32
	l32i a3, a2, 0
	l32i a4, a2, 4
	l32i a5, a2, 8
	l32i a6, a2, 12
	l32i a13, a2, 16
	l32i a2, a2, 20
	beqz a4, .Lk93_ret
	addmi a7, a6, 512
	addmi a14, a6, 1024
	addi a14, a14, 16
	s32i a2, a14, 8
	movi a9, 0
	ssai 0
	ee.zero.accx
	ee.vld.128.ip q7, a13, 16
.Lk93_step:
	l8ui a8, a3, 0
	l8ui a15, a3, 1
	ee.vld.128.ip q3, a13, 16
	sext a8, a8, 7
	s16i a8, a14, 0
	ee.vldbc.16 q0, a14
	l8ui a8, a3, 2
	sext a15, a15, 7
	s16i a15, a14, 0
	ee.vldbc.16 q1, a14
	sext a8, a8, 7
	s16i a8, a14, 0
	ee.vldbc.16 q2, a14
	ee.vld.128.ip q4, a13, 16
	ee.vmul.s16 q0, q0, q3
	ee.vld.128.ip q3, a13, -32
	ee.vmul.s16 q1, q1, q4
	addi a3, a3, 3
	ee.vmul.s16 q2, q2, q3
	mov a10, a6
	ee.vadds.s16 q3, q0, q1
	ee.vsubs.s16 q4, q0, q1
	ee.vadds.s16 q5, q2, q3
	ee.vadds.s16 q6, q2, q4
	addi a14, a14, 16
	ee.vst.128.ip q5, a14, 16
	ee.vsubs.s16 q1, q2, q4
	ee.vst.128.ip q1, a14, 16
	ee.vst.128.ip q6, a14, 16
	ee.vsubs.s16 q1, q2, q3
	ee.vst.128.ip q1, a14, -32
	addmi a11, a6, 256
	mov a12, a7
	ee.vld.128.ip q0, a10, 16
	ee.vld.128.ip q1, a11, 16
	/* old states 0.. and 128.., class +0 */
	ee.vadds.s16 q2, q0, q5
	ee.vsubs.s16 q3, q1, q5
	ee.vmax.s16 q3, q2, q3
	ee.vcmp.gt.s16 q2, q3, q2
	ee.vmulas.s16.accx.ld.ip q4, a10, 16, q2, q7
	ee.vsubs.s16 q2, q0, q5
	ee.vadds.s16 q1, q1, q5
	ee.vmax.s16 q0, q2, q1
	ee.vcmp.gt.s16 q2, q0, q2
	ee.vadds.s16 q2, q2, q2
	ee.vmulas.s16.accx.ld.ip q1, a11, 16, q2, q7
	ee.vzip.16 q3, q0
	ee.srs.accx a8, a9, 0
	ee.zero.accx
	s16i a8, a5, 0
	/* old states 8.. and 136.., class +2 */
	ee.vadds.s16.st.incp q3, a12, q2, q4, q6
	ee.vsubs.s16.st.incp q0, a12, q3, q1, q6
	ee.vmax.s16 q3, q2, q3
	ee.vcmp.gt.s16 q2, q3, q2
	ee.vmulas.s16.accx.ld.ip q0, a10, 16, q2, q7
	ee.vsubs.s16 q2, q4, q6
	ee.vadds.s16 q1, q1, q6
	ee.vmax.s16 q4, q2, q1
	ee.vcmp.gt.s16 q2, q4, q2
	ee.vadds.s16 q2, q2, q2
	ee.vmulas.s16.accx.ld.ip q1, a11, 16, q2, q7
	ee.vzip.16 q3, q4
	ee.srs.accx a8, a9, 0
	ee.zero.accx
	s16i a8, a5, 2
	/* old states 16.. and 144.., class -2 */
	ee.vsubs.s16.st.incp q3, a12, q2, q0, q6
	ee.vadds.s16.st.incp q4, a12, q3, q1, q6
	ee.vmax.s16 q3, q2, q3
	ee.vcmp.gt.s16 q2, q3, q2
	ee.vmulas.s16.accx.ld.ip q4, a10, 16, q2, q7
	ee.vadds.s16 q2, q0, q6
	ee.vsubs.s16 q1, q1, q6
	ee.vmax.s16 q0, q2, q1
	ee.vcmp.gt.s16 q2, q0, q2
	ee.vadds.s16 q2, q2, q2
	ee.vmulas.s16.accx.ld.ip q1, a11, 16, q2, q7
	ee.vzip.16 q3, q0
	ee.srs.accx a8, a9, 0
	ee.zero.accx
	s16i a8, a5, 4
	/* old states 24.. and 152.., class -0 */
	ee.vsubs.s16.st.incp q3, a12, q2, q4, q5
	ee.vadds.s16.st.incp q0, a12, q3, q1, q5
	ee.vmax.s16 q3, q2, q3
	ee.vcmp.gt.s16 q2, q3, q2
	ee.vmulas.s16.accx.ld.ip q0, a10, 16, q2, q7
	ee.vadds.s16 q2, q4, q5
	ee.vsubs.s16 q1, q1, q5
	ee.vld.128.ip q5, a14, 32
	ee.vmax.s16 q4, q2, q1
	ee.vcmp.gt.s16 q2, q4, q2
	ee.vadds.s16 q2, q2, q2
	ee.vmulas.s16.accx.ld.ip q1, a11, 16, q2, q7
	ee.vzip.16 q3, q4
	ee.srs.accx a8, a9, 0
	ee.zero.accx
	s16i a8, a5, 6
	/* old states 32.. and 160.., class +1 */
	ee.vadds.s16.st.incp q3, a12, q2, q0, q5
	ee.vsubs.s16.st.incp q4, a12, q3, q1, q5
	ee.vmax.s16 q3, q2, q3
	ee.vcmp.gt.s16 q2, q3, q2
	ee.vmulas.s16.accx.ld.ip q4, a10, 16, q2, q7
	ee.vsubs.s16 q2, q0, q5
	ee.vadds.s16 q1, q1, q5
	ee.vld.128.ip q6, a14, -16
	ee.vmax.s16 q0, q2, q1
	ee.vcmp.gt.s16 q2, q0, q2
	ee.vadds.s16 q2, q2, q2
	ee.vmulas.s16.accx.ld.ip q1, a11, 16, q2, q7
	ee.vzip.16 q3, q0
	ee.srs.accx a8, a9, 0
	ee.zero.accx
	s16i a8, a5, 8
	/* old states 40.. and 168.., class +3 */
	ee.vadds.s16.st.incp q3, a12, q2, q4, q6
	ee.vsubs.s16.st.incp q0, a12, q3, q1, q6
	ee.vmax.s16 q3, q2, q3
	ee.vcmp.gt.s16 q2, q3, q2
	ee.vmulas.s16.accx.ld.ip q0, a10, 16, q2, q7
	ee.vsubs.s16 q2, q4, q6
	ee.vadds.s16 q1, q1, q6
	ee.vmax.s16 q4, q2, q1
	ee.vcmp.gt.s16 q2, q4, q2
	ee.vadds.s16 q2, q2, q2
	ee.vmulas.s16.accx.ld.ip q1, a11, 16, q2, q7
	ee.vzip.16 q3, q4
	ee.srs.accx a8, a9, 0
	ee.zero.accx
	s16i a8, a5, 10
	/* old states 48.. and 176.., class -3 */
	ee.vsubs.s16.st.incp q3, a12, q2, q0, q6
	ee.vadds.s16.st.incp q4, a12, q3, q1, q6
	ee.vmax.s16 q3, q2, q3
	ee.vcmp.gt.s16 q2, q3, q2
	ee.vmulas.s16.accx.ld.ip q4, a10, 16, q2, q7
	ee.vadds.s16 q2, q0, q6
	ee.vsubs.s16 q1, q1, q6
	ee.vmax.s16 q0, q2, q1
	ee.vcmp.gt.s16 q2, q0, q2
	ee.vadds.s16 q2, q2, q2
	ee.vmulas.s16.accx.ld.ip q1, a11, 16, q2, q7
	ee.vzip.16 q3, q0
	ee.srs.accx a8, a9, 0
	ee.zero.accx
	s16i a8, a5, 12
	/* old states 56.. and 184.., class -1 */
	ee.vsubs.s16.st.incp q3, a12, q2, q4, q5
	ee.vadds.s16.st.incp q0, a12, q3, q1, q5
	ee.vmax.s16 q3, q2, q3
	ee.vcmp.gt.s16 q2, q3, q2
	ee.vmulas.s16.accx.ld.ip q0, a10, 16, q2, q7
	ee.vadds.s16 q2, q4, q5
	ee.vsubs.s16 q1, q1, q5
	ee.vmax.s16 q4, q2, q1
	ee.vcmp.gt.s16 q2, q4, q2
	ee.vadds.s16 q2, q2, q2
	ee.vmulas.s16.accx.ld.ip q1, a11, 16, q2, q7
	ee.vzip.16 q3, q4
	ee.srs.accx a8, a9, 0
	ee.zero.accx
	s16i a8, a5, 14
	/* old states 64.. and 192.., class +3 */
	ee.vadds.s16.st.incp q3, a12, q2, q0, q6
	ee.vsubs.s16.st.incp q4, a12, q3, q1, q6
	ee.vmax.s16 q3, q2, q3
	ee.vcmp.gt.s16 q2, q3, q2
	ee.vmulas.s16.accx.ld.ip q4, a10, 16, q2, q7
	ee.vsubs.s16 q2, q0, q6
	ee.vadds.s16 q1, q1, q6
	ee.vmax.s16 q0, q2, q1
	ee.vcmp.gt.s16 q2, q0, q2
	ee.vadds.s16 q2, q2, q2
	ee.vmulas.s16.accx.ld.ip q1, a11, 16, q2, q7
	ee.vzip.16 q3, q0
	ee.srs.accx a8, a9, 0
	ee.zero.accx
	s16i a8, a5, 16
	/* old states 72.. and 200.., class +1 */
	ee.vadds.s16.st.incp q3, a12, q2, q4, q5
	ee.vsubs.s16.st.incp q0, a12, q3, q1, q5
	ee.vmax.s16 q3, q2, q3
	ee.vcmp.gt.s16 q2, q3, q2
	ee.vmulas.s16.accx.ld.ip q0, a10, 16, q2, q7
	ee.vsubs.s16 q2, q4, q5
	ee.vadds.s16 q1, q1, q5
	ee.vmax.s16 q4, q2, q1
	ee.vcmp.gt.s16 q2, q4, q2
	ee.vadds.s16 q2, q2, q2
	ee.vmulas.s16.accx.ld.ip q1, a11, 16, q2, q7
	ee.vzip.16 q3, q4
	ee.srs.accx a8, a9, 0
	ee.zero.accx
	s16i a8, a5, 18
	/* old states 80.. and 208.., class -1 */
	ee.vsubs.s16.st.incp q3, a12, q2, q0, q5
	ee.vadds.s16.st.incp q4, a12, q3, q1, q5
	ee.vmax.s16 q3, q2, q3
	ee.vcmp.gt.s16 q2, q3, q2
	ee.vmulas.s16.accx.ld.ip q4, a10, 16, q2, q7
	ee.vadds.s16 q2, q0, q5
	ee.vsubs.s16 q1, q1, q5
	ee.vmax.s16 q0, q2, q1
	ee.vcmp.gt.s16 q2, q0, q2
	ee.vadds.s16 q2, q2, q2
	ee.vmulas.s16.accx.ld.ip q1, a11, 16, q2, q7
	ee.vzip.16 q3, q0
	ee.srs.accx a8, a9, 0
	ee.zero.accx
	s16i a8, a5, 20
	/* old states 88.. and 216.., class -3 */
	ee.vsubs.s16.st.incp q3, a12, q2, q4, q6
	ee.vadds.s16.st.incp q0, a12, q3, q1, q6
	ee.vmax.s16 q3, q2, q3
	ee.vcmp.gt.s16 q2, q3, q2
	ee.vmulas.s16.accx.ld.ip q0, a10, 16, q2, q7
	ee.vadds.s16 q2, q4, q6
	ee.vsubs.s16 q1, q1, q6
	ee.vld.128.ip q5, a14, -32
	ee.vmax.s16 q4, q2, q1
	ee.vcmp.gt.s16 q2, q4, q2
	ee.vadds.s16 q2, q2, q2
	ee.vmulas.s16.accx.ld.ip q1, a11, 16, q2, q7
	ee.vzip.16 q3, q4
	ee.srs.accx a8, a9, 0
	ee.zero.accx
	s16i a8, a5, 22
	/* old states 96.. and 224.., class +2 */
	ee.vadds.s16.st.incp q3, a12, q2, q0, q5
	ee.vsubs.s16.st.incp q4, a12, q3, q1, q5
	ee.vmax.s16 q3, q2, q3
	ee.vcmp.gt.s16 q2, q3, q2
	ee.vmulas.s16.accx.ld.ip q4, a10, 16, q2, q7
	ee.vsubs.s16 q2, q0, q5
	ee.vadds.s16 q1, q1, q5
	ee.vld.128.ip q6, a14, -16
	ee.vmax.s16 q0, q2, q1
	ee.vcmp.gt.s16 q2, q0, q2
	ee.vadds.s16 q2, q2, q2
	ee.vmulas.s16.accx.ld.ip q1, a11, 16, q2, q7
	ee.vzip.16 q3, q0
	ee.srs.accx a8, a9, 0
	ee.zero.accx
	s16i a8, a5, 24
	/* old states 104.. and 232.., class +0 */
	ee.vadds.s16.st.incp q3, a12, q2, q4, q6
	ee.vsubs.s16.st.incp q0, a12, q3, q1, q6
	ee.vmax.s16 q3, q2, q3
	ee.vcmp.gt.s16 q2, q3, q2
	ee.vmulas.s16.accx.ld.ip q0, a10, 16, q2, q7
	ee.vsubs.s16 q2, q4, q6
	ee.vadds.s16 q1, q1, q6
	ee.vmax.s16 q4, q2, q1
	ee.vcmp.gt.s16 q2, q4, q2
	ee.vadds.s16 q2, q2, q2
	ee.vmulas.s16.accx.ld.ip q1, a11, 16, q2, q7
	ee.vzip.16 q3, q4
	ee.srs.accx a8, a9, 0
	ee.zero.accx
	s16i a8, a5, 26
	/* old states 112.. and 240.., class -0 */
	ee.vsubs.s16.st.incp q3, a12, q2, q0, q6
	ee.vadds.s16.st.incp q4, a12, q3, q1, q6
	ee.vmax.s16 q3, q2, q3
	ee.vcmp.gt.s16 q2, q3, q2
	ee.vmulas.s16.accx.ld.ip q4, a10, 16, q2, q7
	ee.vadds.s16 q2, q0, q6
	ee.vsubs.s16 q1, q1, q6
	ee.vmax.s16 q0, q2, q1
	ee.vcmp.gt.s16 q2, q0, q2
	ee.vadds.s16 q2, q2, q2
	ee.vmulas.s16.accx.ld.ip q1, a11, 16, q2, q7
	ee.vzip.16 q3, q0
	ee.srs.accx a8, a9, 0
	ee.zero.accx
	s16i a8, a5, 28
	/* old states 120.. and 248.., class -2 */
	ee.vsubs.s16.st.incp q3, a12, q2, q4, q5
	ee.vadds.s16.st.incp q0, a12, q3, q1, q5
	ee.vmax.s16 q3, q2, q3
	ee.vcmp.gt.s16 q2, q3, q2
	ee.vmulas.s16.accx q2, q7
	ee.vadds.s16 q2, q4, q5
	ee.vsubs.s16 q1, q1, q5
	ee.vmax.s16 q4, q2, q1
	ee.vcmp.gt.s16 q2, q4, q2
	ee.vadds.s16 q2, q2, q2
	ee.vmulas.s16.accx q2, q7
	ee.vzip.16 q3, q4
	ee.srs.accx a8, a9, 0
	ee.zero.accx
	s16i a8, a5, 30
	ee.vst.128.ip q3, a12, 16
	ee.vst.128.ip q4, a12, 16
	mov a8, a6
	mov a6, a7
	mov a7, a8
	addi a5, a5, 32
	addi a2, a2, -1
	beqz a2, .Lk93_norm
.Lk93_next:
	addi a4, a4, -1
	bnez a4, .Lk93_step
.Lk93_ret:
	retw.n
.Lk93_norm:
	l32i a2, a14, 8
	ee.vldbc.16 q4, a6
	mov a10, a6
	mov a12, a6
	movi a8, 16
	ee.vld.128.ip q0, a10, 16
	loopnez a8, .Lk93_normend
	ee.vsubs.s16.ld.incp q1, a10, q2, q0, q4
	ee.vst.128.ip q2, a12, 16
	ee.vsubs.s16.ld.incp q0, a10, q3, q1, q4
	ee.vst.128.ip q3, a12, 16
.Lk93_normend:
	j .Lk93_next
	.size k9_acs3_pie, . - k9_acs3_pie
