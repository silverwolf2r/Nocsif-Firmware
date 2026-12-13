/*
 * NocSif — flash-safe shim (see flash_safe.h for the why).
 *
 * One shared stack, two locks:
 *   s_call_mtx  serializes routed calls and guards the fn/arg/result hand-off below (IDF's shared-stack
 *               callback takes no argument, so the op is passed through these statics).
 *   s_stack_mtx the lock IDF's esp_execute_shared_stack_function() takes itself; always taken under
 *               s_call_mtx, so it is never contended.
 * IDF's shared-stack bookkeeping (xtensa_shared_stack_*, the jmp_buf) is global, not per lock, so this
 * shim must be the ONLY user of esp_execute_shared_stack_function() in the image (it is: nothing in IDF
 * or the managed components calls it).
 *
 * Depth tracking: IDF fills the stack with 0xa5 before every call (its stack-overflow canary pattern), so
 * the lowest overwritten word after the call is that call's peak; the maximum is kept for `mem a=stacks`.
 */
#include "flash_safe.h"

#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_cpu.h"
#include "esp_heap_caps.h"
#include "esp_memory_utils.h"
#include "esp_expression_with_stack.h"
#include "esp_log.h"

static const char *TAG = "flash_safe";

static SemaphoreHandle_t s_call_mtx;
static SemaphoreHandle_t s_stack_mtx;
static uint8_t          *s_stack;
static bool              s_rtc;
static volatile bool     s_ready;

static portMUX_TYPE      s_init_mux = portMUX_INITIALIZER_UNLOCKED;
static bool              s_init_claimed;
static volatile bool     s_init_failed;

/* Hand-off to the shared-stack trampoline (guarded by s_call_mtx). */
static nocsif_flash_op_t s_fn;
static void             *s_arg;
static esp_err_t         s_ret;

static uint32_t          s_calls;
static uint32_t          s_max_used;
static volatile uint32_t s_refused;

static void trampoline(void)
{
    s_ret = s_fn(s_arg);
}

bool nocsif_flash_safe_caller_ext(void)
{
    return esp_ptr_external_ram((const void *)esp_cpu_get_sp());
}

esp_err_t nocsif_flash_safe_init(void)
{
    if (s_ready) return ESP_OK;

    /* One initializer; a concurrent caller waits for its verdict (only possible if a PSRAM-stacked task
     * reached a flash op before settings init — not the boot order, but never race on it). */
    portENTER_CRITICAL(&s_init_mux);
    bool mine = !s_init_claimed;
    s_init_claimed = true;
    portEXIT_CRITICAL(&s_init_mux);
    if (!mine) {
        while (!s_ready && !s_init_failed) vTaskDelay(1);
        return s_ready ? ESP_OK : ESP_ERR_NO_MEM;
    }

    s_call_mtx  = xSemaphoreCreateMutex();
    s_stack_mtx = xSemaphoreCreateMutex();
    /* RTC-fast first: internal (legal SP for a flash op) but not DMA-capable, so it costs the contiguous
     * int-DMA pool nothing. Plain internal RAM is the fallback. */
    s_stack = heap_caps_malloc(NOCSIF_FLASH_SAFE_STACK_SZ, MALLOC_CAP_RTCRAM);
    s_rtc   = (s_stack != NULL);
    if (s_stack == NULL) {
        s_stack = heap_caps_malloc(NOCSIF_FLASH_SAFE_STACK_SZ, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }
    if (s_call_mtx == NULL || s_stack_mtx == NULL || s_stack == NULL) {
        ESP_LOGE(TAG, "init failed (mtx %p/%p, stack %p) — PSRAM-stacked flash ops will be refused",
                 (void *)s_call_mtx, (void *)s_stack_mtx, (void *)s_stack);
        s_init_failed = true;
        return ESP_ERR_NO_MEM;
    }
    s_ready = true;
    ESP_LOGI(TAG, "shared flash-op stack: %u B @ %p (%s)", (unsigned)NOCSIF_FLASH_SAFE_STACK_SZ,
             (void *)s_stack, s_rtc ? "RTC-fast" : "internal");
    return ESP_OK;
}

esp_err_t nocsif_flash_safe_call(nocsif_flash_op_t fn, void *arg)
{
    if (!nocsif_flash_safe_caller_ext()) {
        return fn(arg);                                   /* internal stack: the op is legal here */
    }
    if (!s_ready && nocsif_flash_safe_init() != ESP_OK) {
        s_refused++;
        return ESP_ERR_NO_MEM;                            /* refuse rather than assert */
    }

    xSemaphoreTake(s_call_mtx, portMAX_DELAY);
    s_fn  = fn;
    s_arg = arg;
    s_ret = ESP_FAIL;
    esp_execute_shared_stack_function(s_stack_mtx, s_stack,
                                      NOCSIF_FLASH_SAFE_STACK_SZ / sizeof(StackType_t), trampoline);
    esp_err_t r = s_ret;
    s_calls++;
    const uint32_t *w  = (const uint32_t *)s_stack;
    const size_t    nw = NOCSIF_FLASH_SAFE_STACK_SZ / sizeof(uint32_t);
    size_t i = 0;
    while (i < nw && w[i] == 0xa5a5a5a5u) i++;
    const uint32_t used = (uint32_t)((nw - i) * sizeof(uint32_t));
    if (used > s_max_used) s_max_used = used;
    xSemaphoreGive(s_call_mtx);
    return r;
}

void nocsif_flash_safe_stats(nocsif_flash_safe_stats_t *out)
{
    if (out == NULL) return;
    out->stack    = s_stack;
    out->size     = NOCSIF_FLASH_SAFE_STACK_SZ;
    out->rtc      = s_rtc;
    out->calls    = s_calls;
    out->max_used = s_max_used;
    out->refused  = s_refused;
}
