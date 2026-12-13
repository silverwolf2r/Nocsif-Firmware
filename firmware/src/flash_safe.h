/*
 * NocSif — flash-safe shim: run a flash op on an internal stack when the caller's stack is in PSRAM.
 *
 * WHY: every SPI-flash operation (NVS get/set/commit, esp_partition_read/write/erase/mmap, the otadata
 * reads behind esp_ota_get_state_partition) disables or freezes the cache, and IDF then asserts that the
 * CURRENT STACK POINTER is in internal RAM (spi_flash/cache_utils.c esp_task_stack_is_sane_cache_disabled,
 * esp_mm/esp_cache_utils.c s_task_stack_is_sane_when_cache_frozen). The check looks at the SP, not at the
 * task — so a PSRAM-stacked task may do the op as long as the op itself runs on an internal stack.
 *
 * HOW: nocsif_flash_safe_call(fn, arg) checks the caller's SP. Internal stack -> fn(arg) directly (no
 * change, no lock). PSRAM stack -> fn(arg) runs on ONE shared stack via IDF's
 * esp_execute_shared_stack_function(), serialized by a mutex (priority-inheriting). Nested calls from
 * inside fn see an internal SP and take the direct path, so the shim never re-enters itself.
 *
 * The shared stack prefers RTC-fast RAM (internal, NOT DMA-capable, ~8 KB heap region that nothing else
 * uses): IDF's SP checks accept it (CONFIG_ESP_SYSTEM_ALLOW_RTC_FAST_MEM_AS_HEAP=y), and it costs the scarce
 * contiguous int-DMA pool nothing. Falls back to plain internal RAM if the RTC heap cannot hold it.
 *
 * KEEP fn SMALL: only the flash calls themselves (no logging, no hashing, no LVGL) — log on the caller's
 * stack after the call returns. See docs/design/flash-safe-psram-stacks.md for the call-site audit.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- stack-placement flags (one define reverts each move; -D in platformio.ini overrides) ---------- */

/* taskLVGL's 16 KB stack in PSRAM (lvgl_port_cfg_t.task_stack_caps). 0 = internal, as before. */
#ifndef NOCSIF_LVGL_STACK_PSRAM
#define NOCSIF_LVGL_STACK_PSRAM 1
#endif

/* The weather worker's ("nocsif_wx") 8 KB stack in PSRAM (xTaskCreateWithCaps). 0 = internal. */
#ifndef NOCSIF_WX_STACK_PSRAM
#define NOCSIF_WX_STACK_PSRAM 1
#endif

/* Shared internal stack the routed flash ops run on (bytes; IDF minimum 2048). */
#ifndef NOCSIF_FLASH_SAFE_STACK_SZ
#define NOCSIF_FLASH_SAFE_STACK_SZ 4096
#endif

/* ---- API ------------------------------------------------------------------------------------------ */

/* A routed flash op. Runs either on the caller's stack (internal caller) or on the shared stack. */
typedef esp_err_t (*nocsif_flash_op_t)(void *arg);

/* Allocate the shared stack + locks. Idempotent; call early from an internal-stack task (settings init
 * does it, before any PSRAM-stacked task can reach a flash op). */
esp_err_t nocsif_flash_safe_init(void);

/* Run fn(arg) so its flash ops are legal on this task: directly if the caller's stack is internal, else on
 * the shared internal stack. Returns fn's result, or ESP_ERR_NO_MEM if a PSRAM-stacked caller arrives and
 * the shared stack could not be allocated (the op is then NOT run — a refusal, never the assert). */
esp_err_t nocsif_flash_safe_call(nocsif_flash_op_t fn, void *arg);

/* True when the calling task is currently running on a PSRAM stack. */
bool nocsif_flash_safe_caller_ext(void);

typedef struct {
    const void *stack;        /* shared stack base (NULL = not allocated)        */
    uint32_t    size;         /* bytes                                            */
    bool        rtc;          /* true = RTC-fast RAM, false = internal DRAM       */
    uint32_t    calls;        /* routed (switched-stack) calls since boot         */
    uint32_t    max_used;     /* deepest use seen on the shared stack (bytes)     */
    uint32_t    refused;      /* PSRAM callers refused (no shared stack)          */
} nocsif_flash_safe_stats_t;

void nocsif_flash_safe_stats(nocsif_flash_safe_stats_t *out);

#ifdef __cplusplus
}
#endif
