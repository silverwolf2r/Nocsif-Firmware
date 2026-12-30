/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* sdr_os (sdr_os.h) on ESP-IDF / FreeRTOS (SMP, two cores). */

#include "sdr_os.h"

#include "esp_err.h"
#include "esp_freertos_hooks.h"

_Static_assert(CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ == SDR_CYCLES_PER_US,
	       "sdr_os: the radio timing assumes a 240 MHz CPU");

/* 64-bit cycles, one extension per core */

struct sdr_cycles_state {
	uint32_t last;
	uint32_t high;
};

static struct sdr_cycles_state cycles_state[CONFIG_FREERTOS_NUMBER_OF_CORES];

IRAM_ATTR uint64_t sdr_cycles64(void)
{
	sdr_irq_state_t irq = sdr_irq_mask();
	struct sdr_cycles_state *st = &cycles_state[esp_cpu_get_core_id()];
	uint32_t now = sdr_cycles32();
	uint64_t value;

	if (now < st->last) st->high++;
	st->last = now;
	value = ((uint64_t)st->high << 32) | now;
	sdr_irq_restore(irq);
	return value;
}

/* Every tick on each core: the extension sees every wrap of that core's counter. */
static IRAM_ATTR void sdr_cycles_tick(void)
{
	(void)sdr_cycles64();
}

void sdr_os_init(void)
{
	static bool done;

	if (done) return;
	for (UBaseType_t cpu = 0; cpu < CONFIG_FREERTOS_NUMBER_OF_CORES; cpu++) {
		ESP_ERROR_CHECK(esp_register_freertos_tick_hook_for_cpu(sdr_cycles_tick, cpu));
	}
	done = true;
}

/* Sleep */

void sdr_sleep_us(uint32_t us)
{
	const int64_t end = esp_timer_get_time() + us;
	const uint32_t ticks = sdr_sleep_ticks(us, portTICK_PERIOD_MS * 1000U);

	if (ticks > 0U) vTaskDelay(ticks);
	while (esp_timer_get_time() < end) {
	}
}

void sdr_sleep_ms(uint32_t ms)
{
	if (ms > 0U) vTaskDelay(DIV_ROUND_UP(ms, portTICK_PERIOD_MS) + 1U);
}

/* Objects created on first use (mutex, semaphore) */

enum { OBJ_NEW = 0, OBJ_CREATING = 1, OBJ_READY = 2 };

/* true: the caller creates the object now, then calls obj_ready(); false: it exists. */
static bool obj_claim(uint32_t *state)
{
	uint32_t expect = OBJ_NEW;

	if (__atomic_load_n(state, __ATOMIC_ACQUIRE) == OBJ_READY) return false;
	if (__atomic_compare_exchange_n(state, &expect, OBJ_CREATING, false, __ATOMIC_ACQ_REL,
					__ATOMIC_ACQUIRE)) {
		return true;
	}
	/* Another task is creating it (maybe lower priority on this core): sleep. */
	while (__atomic_load_n(state, __ATOMIC_ACQUIRE) != OBJ_READY) vTaskDelay(1);
	return false;
}

static void obj_ready(uint32_t *state)
{
	__atomic_store_n(state, OBJ_READY, __ATOMIC_RELEASE);
}

/* Mutex: recursive */

static void mutex_create(sdr_mutex_t *m)
{
	if (obj_claim(&m->state)) {
		m->handle = xSemaphoreCreateRecursiveMutexStatic(&m->storage);
		obj_ready(&m->state);
	}
}

void sdr_mutex_lock(sdr_mutex_t *m)
{
	mutex_create(m);
	(void)xSemaphoreTakeRecursive(m->handle, portMAX_DELAY);
}

void sdr_mutex_unlock(sdr_mutex_t *m)
{
	(void)xSemaphoreGiveRecursive(m->handle);
}

/* Semaphore: counting */

static SemaphoreHandle_t sem_handle(sdr_sem_t *s)
{
	if (obj_claim(&s->state)) {
		UBaseType_t limit = s->limit > 0U ? s->limit : 1U;
		UBaseType_t initial = s->initial < limit ? s->initial : limit;

		s->handle = xSemaphoreCreateCountingStatic(limit, initial, &s->storage);
		obj_ready(&s->state);
	}
	return s->handle;
}

/* At the limit the give is dropped (the count stays at the limit). */
void sdr_sem_give(sdr_sem_t *s)
{
	(void)xSemaphoreGive(sem_handle(s));
}

void sdr_sem_take(sdr_sem_t *s)
{
	(void)xSemaphoreTake(sem_handle(s), portMAX_DELAY);
}

int sdr_sem_try(sdr_sem_t *s)
{
	return xSemaphoreTake(sem_handle(s), 0) == pdTRUE ? 0 : -EBUSY;
}

/* Tasks */

/* A FreeRTOS task must not return: a task function that does is deleted here. */
static void task_entry(void *arg)
{
	sdr_task_t *task = arg;

	task->fn(NULL);
	vTaskDelete(NULL);
}

int sdr_task_start_pinned(sdr_task_t *task, sdr_task_stack_t *stack, size_t bytes, sdr_task_fn_t fn,
			  int prio, int core, const char *name)
{
	if (task == NULL || stack == NULL || fn == NULL || bytes < configMINIMAL_STACK_SIZE ||
	    bytes > UINT32_MAX || core < 0 || core >= CONFIG_FREERTOS_NUMBER_OF_CORES ||
	    prio < SDR_TASK_PRIO_RADIO || prio >= SDR_TASK_PRIO_BASE) {
		return -EINVAL;
	}
	task->fn = fn;
	task->handle = xTaskCreateStaticPinnedToCore(task_entry, name, (uint32_t)bytes, task,
						     (UBaseType_t)(SDR_TASK_PRIO_BASE - prio), stack,
						     &task->tcb, (BaseType_t)core);
	return task->handle != NULL ? 0 : -ENOMEM;
}
