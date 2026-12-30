/*
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Small kernel-style helpers, no OS calls; each name guarded (IDF defines some of them already).
 */

#ifndef SDR_UTIL_H_
#define SDR_UTIL_H_

#include <stddef.h>
#include <stdint.h>

#ifndef BIT
#define BIT(n) (1UL << (n))
#endif

#ifndef BITS_PER_LONG
#define BITS_PER_LONG (8 * (int)sizeof(long))
#endif

/* Bits h down to l set. */
#ifndef GENMASK
#define GENMASK(h, l) (((~0UL) - (1UL << (l)) + 1) & (~0UL >> (BITS_PER_LONG - 1 - (h))))
#endif

#ifndef LSB_GET
#define LSB_GET(value) ((value) & -(value))
#endif

/* The field of value under mask, shifted down; and value shifted up into mask. */
#ifndef FIELD_GET
#define FIELD_GET(mask, value) (((value) & (mask)) / LSB_GET(mask))
#endif
#ifndef FIELD_PREP
#define FIELD_PREP(mask, value) (((value) * LSB_GET(mask)) & (mask))
#endif

#ifndef ARRAY_SIZE
#define ARRAY_SIZE(array) (sizeof(array) / sizeof((array)[0]))
#endif

#ifndef MIN
#define MIN(a, b) (((a) < (b)) ? (a) : (b))
#endif
#ifndef MAX
#define MAX(a, b) (((a) > (b)) ? (a) : (b))
#endif
#ifndef CLAMP
#define CLAMP(val, low, high) (((val) <= (low)) ? (low) : MIN(val, high))
#endif

#ifndef DIV_ROUND_UP
#define DIV_ROUND_UP(n, d) (((n) + (d) - 1) / (d))
#endif
#ifndef ROUND_UP
#define ROUND_UP(x, align) (DIV_ROUND_UP(x, align) * (align))
#endif

#ifndef ALWAYS_INLINE
#define ALWAYS_INLINE inline __attribute__((always_inline))
#endif

#define SDR_UNUSED(x) (void)(x)

/* sdr_sleep_us() split: scheduler ticks to sleep so that at least SDR_SLEEP_SPIN_US remain to spin. */
#define SDR_SLEEP_SPIN_US 2000U

static inline uint32_t sdr_sleep_ticks(uint32_t us, uint32_t tick_us)
{
	return us >= SDR_SLEEP_SPIN_US + tick_us ? (us - SDR_SLEEP_SPIN_US) / tick_us : 0U;
}

#endif /* SDR_UTIL_H_ */
