/* SPDX-License-Identifier: AGPL-3.0-or-later */
/*
 * memcpy and memset as compiler built-ins for the LTE code (forced include). IDF builds Xtensa files with
 * -fno-builtin-memcpy/-memset, which turned every small copy into a ROM call (DL decode steps 15-140 % slower).
 */
#ifndef SDR_BUILTINS_H_
#define SDR_BUILTINS_H_

#include <string.h>

#define memcpy(d, s, n) __builtin_memcpy((d), (s), (n))
#define memset(d, c, n) __builtin_memset((d), (c), (n))

#endif
