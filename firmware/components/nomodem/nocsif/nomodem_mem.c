/* SPDX-License-Identifier: AGPL-3.0-or-later */
/*
 * The memory of LTE mode inside NocSif.
 *
 * The radio's dump engine writes what it receives into fixed 64 KB banks of internal RAM, which NocSif's heap owns. Taking them
 * away for good would leave Wi-Fi and Bluetooth without memory. So LTE mode is a boot of its own: the request sits in RTC RAM
 * over the restart, is used up here, when the heap is laid out, and only then the heap goes around the banks. Every other
 * boot, also the one after a crash in LTE mode, has all its memory.
 */

#include <stdint.h>
#include <string.h>

#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "heap_memory_layout.h"

#include "nomodem.h"
#include "nomodem_mem.h"

#define ONCE_A 0x4c54454du
#define ONCE_B 0x9e3779b9u

static RTC_NOINIT_ATTR uint32_t once[2];
static bool lte;

bool nomodem_boot(void) { return lte; }

void nomodem_request_boot(void)
{
	once[0] = ONCE_A;
	once[1] = ONCE_B;
}

size_t __real_soc_get_available_memory_regions(soc_memory_region_t *regions);
size_t __real_soc_get_available_memory_region_max_count(void);

/* Room for one more in the caller's array: what is cut out may split a region. */
size_t __wrap_soc_get_available_memory_region_max_count(void)
{
	return __real_soc_get_available_memory_region_max_count() + 2;
}

/* Takes from .. to out of the n regions; they have room for one more. */
static size_t cut_out(soc_memory_region_t *r, size_t n, intptr_t from, intptr_t to)
{
	for (size_t i = 0; i < n; i++) {
		const intptr_t start = r[i].start, end = start + (intptr_t)r[i].size;

		if (end <= from || start >= to) continue;
		if (start < from && end > to) {
			memmove(&r[i + 1], &r[i], (n++ - i) * sizeof(*r));
			r[i + 1].start = to, r[i + 1].size = (size_t)(end - to);
			r[i].size = (size_t)(from - start);
			break;
		}
		if (start < from) r[i].size = (size_t)(from - start);
		else if (end > to) r[i].start = to, r[i].size = (size_t)(end - to);
		else memmove(&r[i], &r[i + 1], (--n - i) * sizeof(*r)), i--;
	}
	return n;
}

size_t __wrap_soc_get_available_memory_regions(soc_memory_region_t *regions)
{
	size_t n = __real_soc_get_available_memory_regions(regions);

	lte = once[0] == ONCE_A && once[1] == ONCE_B;
	once[0] = once[1] = 0;
	if (!lte) return n;
	n = cut_out(regions, n, NOMODEM_BANKS_START, NOMODEM_BANKS_END);
	return cut_out(regions, n, NOMODEM_STACK_START, NOMODEM_STACK_END);
}

void *nomodem_big(size_t bytes)
{
	return heap_caps_aligned_calloc(16, 1, bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
}
