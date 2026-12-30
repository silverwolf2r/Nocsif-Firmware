/* SPDX-License-Identifier: GPL-3.0-or-later */
/* void esp_sdr_fill(uint32_t *p, const uint32_t four[4], uint32_t count): four[] again and again, 64 bytes count times. Both 16-byte aligned. */
	.section .lte_hot.esp_sdr_fill, "ax"
	.align 4
	.global esp_sdr_fill
	.type esp_sdr_fill, @function
esp_sdr_fill:
	entry	a1, 32
	ee.vld.128.ip	q0, a3, 0
	loopnez	a4, .Lfill_end
	ee.vst.128.ip	q0, a2, 16
	ee.vst.128.ip	q0, a2, 16
	ee.vst.128.ip	q0, a2, 16
	ee.vst.128.ip	q0, a2, 16
.Lfill_end:
	retw.n
	.size esp_sdr_fill, . - esp_sdr_fill
