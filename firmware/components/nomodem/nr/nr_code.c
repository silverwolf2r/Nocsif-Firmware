/* SPDX-License-Identifier: AGPL-3.0-or-later */
#include <stdlib.h>
#include <string.h>

#include "srsran.h"
#include "nomodem_mem.h"

#include "nr_code.h"
#include "nr_bg2.h"
#include "nr_dl_priv.h"

/* The most reliable of 512 positions, best first (38.212 table 5.3.1.2-1), and the interleaver (table 5.3.1.1-1). */
static const uint16_t polar_best[80] = {
	511, 510, 509, 507, 503, 495, 508, 479, 506, 505, 447, 501, 494, 502, 499, 493, 383, 478, 491, 477,
	255, 504, 487, 475, 446, 500, 471, 445, 498, 382, 443, 492, 497, 381, 463, 490, 439, 476, 486, 489,
	431, 379, 254, 474, 473, 485, 415, 483, 470, 444, 375, 253, 367, 247, 469, 441, 442, 462, 251, 438,
	467, 351, 496, 461, 380, 437, 459, 378, 239, 488, 430, 484, 319, 435, 377, 455, 472, 223, 414, 427,
};
/* The same of 256, for 216 sent bits (2 CCEs): the first 84 are never used then (5.4.1.1). At least 36 at a time: their order does not matter. */
static const uint8_t polar_best256[76] = {
	125, 126, 127, 183, 187, 189, 190, 191, 207, 215, 219, 221, 222, 223, 231, 234, 235, 236, 237, 238,
	239, 241, 242, 243, 244, 245, 246, 247, 248, 249, 250, 251, 252, 253, 254, 255, 220, 123, 175, 233,
	230, 218, 119, 159, 229, 217, 188, 214, 111, 227, 186, 213, 95, 206, 240, 185, 211, 182, 205, 124,
	232, 181, 203, 122, 174, 228, 179, 199, 121, 173, 118, 158, 216, 226, 171, 212,
};
static const uint8_t polar_il[164] = {
	0, 2, 4, 7, 9, 14, 19, 20, 24, 25, 26, 28, 31, 34, 42, 45, 49, 50, 51, 53, 54, 56, 58, 59,
	61, 62, 65, 66, 67, 69, 70, 71, 72, 76, 77, 81, 82, 83, 87, 88, 89, 91, 93, 95, 98, 101, 104, 106,
	108, 110, 111, 113, 115, 118, 119, 120, 122, 123, 126, 127, 129, 132, 134, 138, 139, 140, 1, 3, 5, 8, 10, 15,
	21, 27, 29, 32, 35, 43, 46, 52, 55, 57, 60, 63, 68, 73, 78, 84, 90, 92, 94, 96, 99, 102, 105, 107,
	109, 112, 114, 116, 121, 124, 128, 130, 133, 135, 141, 6, 11, 16, 22, 30, 33, 36, 44, 47, 64, 74, 79, 85,
	97, 100, 103, 117, 125, 131, 136, 142, 12, 17, 23, 37, 48, 75, 80, 86, 137, 143, 13, 18, 38, 144, 39, 145,
	40, 146, 41, 147, 148, 149, 150, 151, 152, 153, 154, 155, 156, 157, 158, 159, 160, 161, 162, 163,
};

int nr_polar_place(int e, int n)
{
	static const uint8_t sub[32] = {0, 1, 2, 4, 3, 5, 6, 7, 8, 16, 9, 17, 10, 18, 11, 19,
					12, 20, 13, 21, 14, 22, 15, 23, 24, 25, 26, 28, 27, 29, 30, 31};
	const int run = n / 32;
	return sub[e % n / run] * run + e % run;
}

/* Successive cancellation: l: n values, then room for n more; x: the partial sums, 0 or -1; data: how many bits before each place
 * carry data. Branches with a simple rule are decided at once: none carries data, one (the last: a repetition), all but one, all. */
static void polar(int16_t *l, int n, int16_t *x, const uint8_t *data)
{
	const int h = n / 2, k = data[n] - data[0];
	int16_t *out = l + n;
	if (k == 0) {
		memset(x, 0, 2 * (size_t)n);
		return;
	}
	if (k == 1) {
		int sum = 0;
		for (int i = 0; i < n; i++) sum += l[i];
		memset(x, sum < 0 ? 0xff : 0, 2 * (size_t)n);
		return;
	}
	if (k >= n - 1) {
		int odd = 0, weak = 0;
		for (int i = 0; i < n; i++) {
			odd ^= x[i] = (int16_t)(l[i] >> 15);
			if (abs(l[i]) < abs(l[weak])) weak = i;
		}
		if (k < n) x[weak] ^= (int16_t)odd;	/* the first one is 0: the sum is even */
		return;
	}
	if (h >= 8) nr_polar_f(l, out, h / 8);
	else for (int i = 0; i < h; i++) {
		const int a = abs(l[i]), b = abs(l[i + h]), m = a < b ? a : b;
		out[i] = (int16_t)((l[i] ^ l[i + h]) < 0 ? -m : m);
	}
	polar(out, h, x, data);
	if (h >= 8) nr_polar_g(l, out, h / 8, x);
	else for (int i = 0; i < h; i++) {
		const int v = l[i + h] + (x[i] ? -l[i] : l[i]);
		out[i] = (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
	}
	polar(out, h, x + h, data + h);
	if (h >= 8) nr_polar_x(x, h / 8);
	else for (int i = 0; i < h; i++) x[i] ^= x[i + h];
}

void nr_polar_read(int16_t *llr, int n, int k, uint8_t *bits)
{
	int16_t u[512] __attribute__((aligned(16)));
	uint8_t data[513] = {0};
	for (int i = 0; i < k; i++) data[(n == 512 ? polar_best[i] : polar_best256[i]) + 1] = 1;
	for (int i = 0; i < n; i++) data[i + 1] += data[i];
	polar(llr, n, u, data);
	for (int h = n / 2; h; h /= 2)	/* back from the sums to the bits */
		for (int i = 0; i < n; i += 2 * h) {
			if (h >= 8) nr_polar_x(u + i, h / 8);
			else for (int j = i; j < i + h; j++) u[j] ^= u[j + h];
		}
	for (int m = 0, at = 0; m < 164; m++) {
		if (polar_il[m] < 164 - k) continue;
		while (data[at + 1] == data[at]) at++;
		bits[polar_il[m] - (164 - k)] = (uint8_t)(u[at++] & 1);
	}
}

void nr_polar_encode(const uint8_t *bits, int k, uint8_t *code)
{
	uint8_t data[512] = {0};
	memset(code, 0, 512);
	for (int i = 0; i < k; i++) data[polar_best[i]] = 1;
	for (int m = 0, at = 0; m < 164; m++) {
		if (polar_il[m] < 164 - k) continue;
		while (!data[at]) at++;
		code[at++] = bits[polar_il[m] - (164 - k)];
	}
	for (int h = 1; h < 512; h *= 2)
		for (int i = 0; i < 512; i += 2 * h)
			for (int j = i; j < i + h; j++) code[j] ^= code[j + h];
}

void nr_ldpc_plan(int tbs, struct nr_ldpc *p)
{
	const int b = tbs + 16, kb = b > 640 ? 10 : b > 560 ? 9 : b > 192 ? 8 : 6;
	*p = (struct nr_ldpc){.tbs = tbs, .k = b, .info = kb, .z = 1 << 30};
	static const uint8_t odd[8] = {2, 3, 5, 7, 9, 11, 13, 15};	/* z = odd x 2^j <= 384 (table 5.3.2-1) */
	for (int s = 0; s < 8; s++)
		for (int z = odd[s]; z <= 384; z *= 2)
			if (kb * z >= b && z < p->z) p->z = z, p->set = s;
	p->n = 50 * p->z;
}

static int edges(int rows)
{
	int n = 0;
	for (int r = 0; r < rows; r++) n += bg2_deg[r];
	return n;
}

/* A column in the row's work space: z rounded up to whole vectors. */
static int stride(const struct nr_ldpc *p) { return (p->z + 15) & ~15; }

size_t nr_ldpc_bytes(const struct nr_ldpc *p, int rows)
{
	return (size_t)((52 * p->z + 15) & ~15) + (size_t)(10 + edges(rows)) * (size_t)stride(p);
}

/* The hard decisions as bytes, CRC16 (38.212 5.1) at the end: whether it agrees. */
static bool hard(const struct nr_ldpc *p, const int8_t *v, uint8_t *out)
{
	static srsran_crc_t *crc;
	if (!crc && !(crc = nomodem_big(sizeof(*crc)))) return 0;
	if (!crc->order) srsran_crc_init(crc, 0x11021, 16);
	bool any = false;	/* nothing known yet looks like zeros, and their checksum is right */
	for (int i = 0; i < p->k; i++) out[i / 8] = (uint8_t)(out[i / 8] << 1 | (v[i] < 0)), any |= v[i] < 0;
	return any && srsran_crc_checksum_byte(crc, out, p->k) == 0;
}

/* Layered: each row works on what the rows before it left. */
int nr_ldpc_decode(const struct nr_ldpc *p, int8_t *mem, int rows, int rounds, uint8_t *out)
{
	const size_t z = (size_t)p->z;
	const int step = stride(p);
	int8_t *v = mem + ((52 * z + 15) & ~(size_t)15), *msg = v + 10 * step;
	memset(msg, 0, (size_t)edges(rows) * (size_t)step);
	memset(mem + p->k, 127, 10 * z - (size_t)p->k);	/* the filler bits are 0 */
	/* A row from the 5th on has a parity column of its own: if nothing of that came, it says nothing. */
	bool idle[42] = {false};
	for (int r = 4; r < rows; r++) {
		const int8_t *x = mem + (size_t)(10 + r) * z;
		size_t i = 0;
		while (i < z && !x[i]) i++;
		idle[r] = i == z;
	}
	for (int round = 1; round <= rounds; round++) {
		int8_t *m = msg;
		for (int r = 0, e = 0; r < rows; e += bg2_deg[r++]) {
			const int columns = bg2_deg[r];
			if (idle[r]) continue;
			for (int back = 0; back < 2; back++) {
				for (int c = 0; c < columns; c++) {
					int8_t *x = mem + bg2_col[e + c] * z, *y = v + c * step;
					const size_t s = bg2_shift[p->set][e + c] % z;
					if (back) memcpy(x + s, y, z - s), memcpy(x, y + z - s, s);
					else memcpy(y, x + s, z - s), memcpy(y + z - s, x, s);
				}
				if (!back) nr_ldpc_row(v, m, columns, step / 16, step);
			}
			m += columns * step;
		}
		if (hard(p, mem, out)) return round;
	}
	return 0;
}
