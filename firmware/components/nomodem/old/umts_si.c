/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* umts_si.h. Unaligned PER by hand: 25.331 11.2 (SystemInformation-BCH), 10.2.48.8 (the blocks). */
#include <string.h>

#include "umts_si.h"

struct bits { const uint8_t *b; int at, end; bool packed, bad; };

static unsigned get(struct bits *r, int n)
{
	unsigned v = 0;
	if (r->at + n > r->end) return r->bad = true, 0;
	for (; n > 0; n--, r->at++) v = v << 1 | (r->packed ? r->b[r->at / 8] >> (7 - r->at % 8) & 1U : r->b[r->at] & 1U);
	return v;
}

void umts_si_reset(struct umts_si *s) { memset(s, 0, sizeof(*s)); }

static int slot_of(unsigned type) { return type == 0 ? 0 : type == 1 ? 1 : type == 3 ? 2 : -1; }

/* A whole block. */
static void whole(struct umts_si *s, unsigned type, struct bits r)
{
	if (type == 0) {	/* master: an extension? its tag, the network's kind (0: GSM-MAP, 2: with ANSI-41 beside it), country, network */
		(void)get(&r, 1 + 3);
		const unsigned kind = get(&r, 2);
		unsigned d[6] = {0};
		for (int i = 0; i < 3; i++) d[i] = get(&r, 4);
		const int digits = 2 + (int)get(&r, 1);
		for (int i = 0; i < digits; i++) d[3 + i] = get(&r, 4);
		if (r.bad || kind == 1 || kind == 3) return;
		for (int i = 0; i < 6; i++) if (d[i] > 9) return;
		s->mcc = (uint16_t)(100 * d[0] + 10 * d[1] + d[2]);
		s->mnc = (uint16_t)(digits == 3 ? 100 * d[3] + 10 * d[4] + d[5] : 10 * d[3] + d[4]);
		s->mnc_digits = (uint8_t)digits, s->plmn = true;
	} else if (type == 1) {	/* three optional parts, then the core network's own octets: the area's number */
		(void)get(&r, 3);
		const unsigned octets = get(&r, 3) + 1, lac = get(&r, 16);
		if (!r.bad && octets >= 2) s->lac = (uint16_t)lac, s->area = true;
	} else if (type == 3) {	/* an extension? is there a type 4? the cell's number */
		(void)get(&r, 2);
		const unsigned id = get(&r, 28);
		if (!r.bad) s->cell_id = id, s->cell = true;
	}
}

static void segment(struct umts_si *s, struct bits *r, unsigned type, unsigned index, unsigned count, int n)
{
	const int k = slot_of(type), from = r->at;
	r->at += n;
	if (r->at > r->end) { r->bad = true; return; }
	if (k < 0 || index > 15) return;
	struct umts_part *p = &s->part[k];
	if (count) {	/* the first one says how many there are */
		if (p->n != count) p->have = 0, p->n = (uint8_t)count;
		if (count == 1) { whole(s, type, (struct bits){r->b, from, from + n, false, false}); return; }
	}
	for (int i = 0; i < n; i++) {
		const int at = 222 * (int)index + i;
		p->bit[at / 8] = (uint8_t)((p->bit[at / 8] & ~(0x80 >> at % 8)) | (r->b[from + i] ? 0x80 >> at % 8 : 0));
	}
	p->have |= (uint16_t)(1U << index);
	if (p->n && index == p->n - 1U) p->last = (uint16_t)n;
	if (!p->n || p->have != (1U << p->n) - 1U) return;
	whole(s, type, (struct bits){p->bit, 0, 222 * (p->n - 1) + p->last, true, false});
	p->have = 0;	/* the next time anew: it may have changed */
}

/* The pieces a block may be made of. */
static void first(struct umts_si *s, struct bits *r, bool brief)
{
	const unsigned type = get(r, 5), count = get(r, 4) + 1;
	segment(s, r, type, 0, count, brief ? (int)get(r, 8) + 1 : 222);
}
static void later(struct umts_si *s, struct bits *r, bool brief)
{
	const unsigned type = get(r, 5), index = get(r, 4) + 1;
	segment(s, r, type, index, 0, brief ? (int)get(r, 8) + 1 : 222);
}
static void list(struct umts_si *s, struct bits *r)
{
	for (int n = (int)get(r, 4) + 1; n > 0 && !r->bad; n--) {
		const unsigned type = get(r, 5);
		const int size = (int)get(r, 8) + 1, from = r->at;
		r->at += size;
		if (r->at > r->end) { r->bad = true; return; }
		whole(s, type, (struct bits){r->b, from, from + size, false, false});
	}
}

bool umts_si_block(struct umts_si *s, const uint8_t bits[UMTS_SI_BITS])
{
	struct bits r = {bits, 11, UMTS_SI_BITS, false, false};	/* behind the frame number */
	s->blocks++;
	switch (get(&r, 4)) {
	case 1: first(s, &r, false); break;
	case 2: later(s, &r, false); break;
	case 3: later(s, &r, true); break;
	case 4: later(s, &r, true), first(s, &r, true); break;
	case 5: later(s, &r, true), list(s, &r); break;
	case 6: later(s, &r, true), list(s, &r), first(s, &r, true); break;
	case 7: list(s, &r); break;
	case 8: list(s, &r), first(s, &r, true); break;
	case 9: { const unsigned type = get(&r, 5); whole(s, type, (struct bits){bits, r.at, UMTS_SI_BITS, false, false}); break; }
	case 10: later(s, &r, false); break;
	default: break;
	}
	return s->plmn && s->area && s->cell;
}
