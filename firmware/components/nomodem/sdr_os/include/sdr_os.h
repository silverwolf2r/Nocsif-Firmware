/*
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * sdr_os: the only OS door of the radio library (ESP-IDF / FreeRTOS); no OS type in the interface except
 * through sdr_*_t. Cycle counts are per-core CCOUNT at 240 MHz: compare only values read on the same core.
 */

#ifndef SDR_OS_H_
#define SDR_OS_H_

#include <errno.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "sdkconfig.h"

#include "esp_attr.h"
#include "esp_cpu.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_rom_sys.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "xtensa/config/core.h"
#include "xtensa/xtruntime.h"

#include "sdr_util.h"

/* Cycle counter */

#define SDR_CYCLES_PER_US 240U

/* CCOUNT of the calling core; inlined, so it runs from wherever its caller runs. */
static ALWAYS_INLINE uint32_t sdr_cycles32(void)
{
	return (uint32_t)esp_cpu_get_cycle_count();
}

/* 64-bit cycles since boot on the calling core (IRAM). */
uint64_t sdr_cycles64(void);

static ALWAYS_INLINE uint32_t sdr_cycles_per_sec(void)
{
	return SDR_CYCLES_PER_US * 1000000U;
}

/* Microseconds to cycles, rounded up. */
static ALWAYS_INLINE uint32_t sdr_us_to_cycles(uint32_t us)
{
	return us * SDR_CYCLES_PER_US;
}

/* Cycles to microseconds, rounded down. */
static ALWAYS_INLINE uint32_t sdr_cycles_to_us(uint32_t cycles)
{
	return cycles / SDR_CYCLES_PER_US;
}

/* Wait until CCOUNT reaches target, exact to the cycle (one read, then a zero-overhead loop of 1-cycle nops):
 * two waits end exactly target2 - target1 apart; a passed target returns at once. Interrupts masked, IRAM
 * caller, never inside a compiler hardware loop (launder its counter through an empty asm). The 3-byte _nop
 * keeps the assembler from padding the loop. */
static ALWAYS_INLINE void sdr_wait_cycle(uint32_t target)
{
	uint32_t n;

	__asm__ __volatile__("rsr.ccount %0\n\t"
			     "sub %0, %1, %0\n\t"
			     "loopgtz %0, 1f\n\t"
			     "_nop\n"
			     "1:\n\t"
			     : "=&a"(n)
			     : "a"(target)
			     : "memory");
}

/* Time and sleep */

/* Milliseconds since boot. */
static inline int64_t sdr_uptime_ms(void)
{
	return esp_timer_get_time() / 1000;
}

/* sdr_sleep_us: sleep until a deadline (esp_timer), never less; whole ticks only while >= SDR_SLEEP_SPIN_US
 * (2 ms) would remain, the rest spins (absorbs a tick ending 1 ms early or late). sdr_sleep_ms: no timed edge
 * after it: at least ms, all in the scheduler. */
void sdr_sleep_ms(uint32_t ms);
void sdr_sleep_us(uint32_t us);

/* Spin for us microseconds (ROM delay loop on CCOUNT; usable from IRAM). */
static ALWAYS_INLINE void sdr_busy_wait_us(uint32_t us)
{
	esp_rom_delay_us(us);
}

/* Locks */

/* A sleeping recursive lock, waits forever; zeroed is valid (created on first lock, static storage). */
typedef struct sdr_mutex {
	SemaphoreHandle_t handle;
	StaticSemaphore_t storage;
	uint32_t state;
} sdr_mutex_t;

#define SDR_MUTEX_DEFINE(name) sdr_mutex_t name

void sdr_mutex_lock(sdr_mutex_t *m);
void sdr_mutex_unlock(sdr_mutex_t *m);

/* Interrupt mask (calling core only) */

/* Interrupt levels 1 to XCHAL_EXCM_LEVEL (3) masked; inlined, usable from IRAM. */
typedef unsigned int sdr_irq_state_t;

static ALWAYS_INLINE sdr_irq_state_t sdr_irq_mask(void)
{
	return XTOS_SET_INTLEVEL(XCHAL_EXCM_LEVEL);
}

static ALWAYS_INLINE void sdr_irq_restore(sdr_irq_state_t state)
{
	XTOS_RESTORE_INTLEVEL(state);
}

/* Random: hardware RNG (a true source while the radio is on) */

static inline void sdr_random_fill(void *buf, size_t len)
{
	esp_fill_random(buf, len);
}

/* Atomics (S32C1I: the object must be in internal RAM), sequentially consistent, IRAM-safe; set/or/and/dec
 * return the old value, cas true if swapped. */

typedef long sdr_atomic_t;
typedef long sdr_atomic_val_t;

static ALWAYS_INLINE sdr_atomic_val_t sdr_atomic_get(const sdr_atomic_t *t)
{
	return __atomic_load_n(t, __ATOMIC_SEQ_CST);
}

static ALWAYS_INLINE sdr_atomic_val_t sdr_atomic_set(sdr_atomic_t *t, sdr_atomic_val_t v)
{
	return __atomic_exchange_n(t, v, __ATOMIC_SEQ_CST);
}

static ALWAYS_INLINE sdr_atomic_val_t sdr_atomic_or(sdr_atomic_t *t, sdr_atomic_val_t v)
{
	return __atomic_fetch_or(t, v, __ATOMIC_SEQ_CST);
}

static ALWAYS_INLINE sdr_atomic_val_t sdr_atomic_and(sdr_atomic_t *t, sdr_atomic_val_t v)
{
	return __atomic_fetch_and(t, v, __ATOMIC_SEQ_CST);
}

static ALWAYS_INLINE sdr_atomic_val_t sdr_atomic_dec(sdr_atomic_t *t)
{
	return __atomic_fetch_sub(t, 1, __ATOMIC_SEQ_CST);
}

static ALWAYS_INLINE bool sdr_atomic_cas(sdr_atomic_t *t, sdr_atomic_val_t old, sdr_atomic_val_t new_value)
{
	return __atomic_compare_exchange_n(t, &old, new_value, false, __ATOMIC_SEQ_CST,
					   __ATOMIC_SEQ_CST);
}

/* Semaphores */

/* Counting semaphore; created on first use from its own static storage with its definition's count and limit. */
typedef struct sdr_sem {
	SemaphoreHandle_t handle;
	StaticSemaphore_t storage;
	uint32_t state;
	uint32_t initial;
	uint32_t limit;
} sdr_sem_t;

#define SDR_SEM_DEFINE(name, initial_count, count_limit)                                          \
	sdr_sem_t name = {.initial = (initial_count), .limit = (count_limit)}

/* take waits forever; try: 0 when taken, -EBUSY when not. */
void sdr_sem_give(sdr_sem_t *s);
void sdr_sem_take(sdr_sem_t *s);
int sdr_sem_try(sdr_sem_t *s);

/* Tasks */

/* prio 0 = FreeRTOS SDR_TASK_PRIO_BASE (22, PHY worker, IDF's esp_timer level); SDR_TASK_PRIO_RADIO (-1) = 23,
 * the top for applications (24: IDF IPC). Valid: -1 .. SDR_TASK_PRIO_BASE - 1. */
#define SDR_TASK_PRIO_BASE   (configMAX_PRIORITIES - 3)
#define SDR_TASK_PRIO_RADIO  (-1)
#define SDR_TASK_PRIO_WORKER 0

typedef void (*sdr_task_fn_t)(void *arg);

typedef struct sdr_task {
	StaticTask_t tcb;
	TaskHandle_t handle; /* for FreeRTOS queries (stack high-water mark, ...) */
	sdr_task_fn_t fn;
} sdr_task_t;

/* A task stack in internal RAM; bytes is its size (FreeRTOS on IDF counts stacks in bytes). */
typedef StackType_t sdr_task_stack_t;
#define SDR_TASK_STACK_DEFINE(name, bytes) sdr_task_stack_t name[(bytes)] __attribute__((aligned(16)))

/* Start fn(NULL) pinned to core; 0, -EINVAL (core or prio), -ENOMEM. fn may return. */
int sdr_task_start_pinned(sdr_task_t *task, sdr_task_stack_t *stack, size_t bytes, sdr_task_fn_t fn,
			  int prio, int core, const char *name);

/* Memory, attributes */

static inline void *sdr_malloc(size_t n)
{
	return heap_caps_malloc(n, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
}

/* SDR_RTC_NOINIT: kept over a reset (RTC slow memory, not zeroed). */
#define SDR_NOINLINE        __attribute__((noinline))
#define SDR_RTC_NOINIT      RTC_NOINIT_ATTR

/* Log */

#define SDR_LOG_TAG "esp_sdr"
#define SDR_LOGE(fmt, ...) ESP_LOGE(SDR_LOG_TAG, fmt, ##__VA_ARGS__)
#define SDR_LOGI(fmt, ...) ESP_LOGI(SDR_LOG_TAG, fmt, ##__VA_ARGS__)

/* Console (sdr_console.c): output straight into the USB-Serial-JTAG FIFO: IDF's stdio drops lines after
 * interrupts-off windows. Ends full packets with an empty one; a FIFO full for 500 ms means the host is gone (bytes
 * dropped). Tasks only. With CONFIG_ESP_CONSOLE_UART (boards whose USB port is a USB-UART bridge on UART0), the same
 * goes into that UART's FIFO instead. */

/* Write len bytes; 0 when all went into the FIFO, -1 when some were dropped. */
int sdr_console_write(const char *buf, size_t len);
/* Bytes as they are (sdr_console_write() makes "\r\n" of a newline). -1: the host does not read. */
int sdr_console_write_raw(const void *buf, size_t len);

/* printf into a 160-byte stack buffer (longer lines: heap), then sdr_console_write(). */
int sdr_console_printf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
int sdr_console_vprintf(const char *fmt, va_list ap);

/* End of a reply: send what is in the FIFO, then an empty packet. */
void sdr_console_sync(void);

/* One received byte, or -1 when none is waiting. */
int sdr_console_getc(void);

/* Init */

/* Registers the per-core tick hooks of sdr_cycles64(); creates nothing else. Call once, early. */
void sdr_os_init(void);

#endif /* SDR_OS_H_ */
