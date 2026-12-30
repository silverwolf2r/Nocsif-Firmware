/*
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * srsran_vec_*_malloc() shims: one bump arena allocated once (pusch_arena_init()); pusch_arena_reset() before
 * each encode or decode.
 */
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <complex.h>
#include "sdr_os.h"
#include "srsran.h"
#include <esp_sdr/msg3_real.h>
#include "lte_phy_internal.h"
#include "nomodem_mem.h"

/* Large Msg4 decodes can borrow temporary bank space after PDSCH demapping. */
#ifndef PUSCH_ARENA_BYTES
#define PUSCH_ARENA_BYTES (27U * 1024U)
#endif

static uint8_t *pusch_arena; /* PUSCH_ARENA_BYTES, 16-byte aligned */
static struct pusch_workspace arena;

static inline struct pusch_workspace *arena_now(void)
{
	return &arena;
}

int pusch_arena_init(void)
{
	if (pusch_arena == NULL) {
		/* PSRAM: slower, but only cells that were found come here, and NocSif's screens need the internal memory. */
		uint8_t *block = nomodem_big(PUSCH_ARENA_BYTES + 15U);

		if (block == NULL) {
			return -ENOMEM;
		}
		pusch_arena = (uint8_t *)(((uintptr_t)block + 15U) & ~(uintptr_t)15U);
		memset(pusch_arena, 0, PUSCH_ARENA_BYTES);
	}
	if (arena.data == NULL) {
		arena = (struct pusch_workspace){.data = pusch_arena, .capacity = PUSCH_ARENA_BYTES};
	}
	return 0;
}

void pusch_arena_reset(void)
{
	arena_now()->used = 0;
}

/* Checkpoint/rewind (LIFO) so msg3_real_encode.c can reclaim dead stage buffers; keeps the arena within ~24 KB.
 * Rewind only to a mark taken before anything still live. */
size_t pusch_arena_mark(void)
{
	return arena_now()->used;
}

void pusch_arena_rewind(size_t mark)
{
	arena_now()->used = mark;
}

struct pusch_workspace pusch_arena_exchange(struct pusch_workspace workspace)
{
	struct pusch_workspace *a = arena_now();
	struct pusch_workspace previous = *a;
	*a = workspace;
	return previous;
}

static void* arena_alloc(uint32_t size)
{
	struct pusch_workspace *a = arena_now();
	if (a->data == NULL && pusch_arena_init() != 0) {
		return NULL;
	}
	size = size ? size : 1;
	/* The FFT's vector loads require 16-byte alignment. */
	size_t aligned_off = (a->used + 15U) & ~(size_t)15U;
	if (aligned_off > a->capacity || size > a->capacity - aligned_off) {
		return NULL;
	}
	void* p = a->data + aligned_off;
	a->used = aligned_off + size;
	return p;
}

void* pusch_arena_alloc(uint32_t size) { return arena_alloc(size); }

uint16_t* srsran_vec_u16_malloc(uint32_t num) { return arena_alloc(sizeof(uint16_t) * num); }
int16_t* srsran_vec_i16_malloc(uint32_t num) { return arena_alloc(sizeof(int16_t) * num); }
cf_t* srsran_vec_cf_malloc(uint32_t num) { return arena_alloc(sizeof(cf_t) * num); }
void srsran_vec_sc_prod_fcc(const float* x, const cf_t h, cf_t* z, const uint32_t len)
{
  for (uint32_t i = 0; i < len; i++) z[i] = x[i] * h;
}

/* srsRAN's debug hooks (was debugstub.c): verbose level 0, its prints off. */
int get_srsran_verbose_level(void) { return 0; }
bool is_handler_registered(void) { return true; } // suppress internal printf path
void srsran_phy_log_print(phy_logger_level_t level, const char* fmt, ...) { (void)level; (void)fmt; }
