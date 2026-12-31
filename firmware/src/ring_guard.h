/*
 * ring_guard.h — lets the owner of a lock-free capture ring free it after a stop.
 *
 * The capture rings (Wi-Fi parser, Wi-Fi PCAP, BLE PCAP) have a producer on a radio task and a consumer on
 * a worker, with only an "active" flag between them. Clearing that flag stops NEW accesses, but one may
 * still be in progress on the other core, so the buffer could not be freed. Each side now marks itself
 * inside while it touches the ring; the owner clears the flag, waits for the marks to clear, then frees.
 *
 * Why it is safe: a side sets its mark and THEN reads the flag; the owner clears the flag and THEN reads
 * the mark, with a full barrier between the two steps on both sides. At least one of them sees the other.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

typedef volatile uint32_t nocsif_ring_mark_t;     /* one per side; that side is a single task */

/* Enter the ring if it is active. True → the ring stays allocated until nocsif_ring_leave. */
static inline bool nocsif_ring_enter(nocsif_ring_mark_t *mark, const volatile bool *active)
{
    if (!*active) return false;                   /* the common case costs one read */
    __atomic_store_n(mark, 1u, __ATOMIC_SEQ_CST);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    if (*active) return true;
    __atomic_store_n(mark, 0u, __ATOMIC_RELEASE);
    return false;
}

static inline void nocsif_ring_leave(nocsif_ring_mark_t *mark)
{
    __atomic_store_n(mark, 0u, __ATOMIC_RELEASE);
}

/* Owner side, AFTER clearing the active flag: wait until that side is out. False on timeout — then keep
 * the buffer (the next start reuses it). Blocks the calling task; never call it from the marked side. */
static inline bool nocsif_ring_wait_out(const nocsif_ring_mark_t *mark, uint32_t timeout_ms)
{
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    const TickType_t t0 = xTaskGetTickCount();
    while (__atomic_load_n(mark, __ATOMIC_ACQUIRE) != 0) {
        if (xTaskGetTickCount() - t0 > pdMS_TO_TICKS(timeout_ms)) return false;
        vTaskDelay(1);
    }
    return true;
}
