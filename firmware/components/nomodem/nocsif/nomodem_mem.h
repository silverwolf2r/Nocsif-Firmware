/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* The memory of LTE mode inside NocSif (nomodem_mem.c). */
#ifndef NOMODEM_MEM_H_
#define NOMODEM_MEM_H_

#include <stdbool.h>
#include <stddef.h>

/* 1 << 16 bytes each, 64 KB aligned: the dump engine's banks 1 and 2, kept out of the heap in an LTE mode boot. */
#define NOMODEM_BANKS_START 0x3fcc0000
#define NOMODEM_BANKS_END   0x3fce0000
/* The scan task's stack in an LTE mode boot, also kept out of the heap: no bank may hold it, for the CPUs cannot reach a bank while the
 * engine writes there (esp_sdr_rx_span.c). */
#define NOMODEM_STACK_START 0x3fcf4000
#define NOMODEM_STACK_END   0x3fcf8000

/* Zeroed PSRAM, 16-byte aligned, for good. NULL: none left. */
void *nomodem_big(size_t bytes);

#endif
