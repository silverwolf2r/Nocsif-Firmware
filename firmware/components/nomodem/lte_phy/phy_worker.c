/* SPDX-License-Identifier: AGPL-3.0-or-later */
#include <errno.h>

#include "sdr_os.h"
#include "lte_phy_internal.h"
#include "nomodem_mem.h"
#include "scan.h"

_Static_assert(SCAN_FLOATS * sizeof(float) + 6144 <= 65536, "bank 1 holds both");

#define PHY_STACK_BYTES 6144
/* The radio task runs on core 1 (the app's LTE_RADIO_CORE): the worker takes the other core. */
#define PHY_WORKER_CORE_DEFAULT 0
/* NocSif: behind the scan's work memory in bank 1 (scan_init()). The worker rests while a span capture has that bank. */
static sdr_task_stack_t *const phy_stack = (sdr_task_stack_t *)(NOMODEM_BANKS_START + SCAN_FLOATS * sizeof(float));
SDR_SEM_DEFINE(phy_start, 0, 1);
SDR_SEM_DEFINE(phy_done, 0, 1);
static sdr_task_t phy_thread;
static void (*phy_job)(void *);
static void *phy_arg;
static bool started;
static int phy_core;
static bool job_pending;

static void phy_worker(void *arg)
{
	SDR_UNUSED(arg);

	for (;;) {
		sdr_sem_take(&phy_start);
		phy_job(phy_arg);
		sdr_sem_give(&phy_done);
	}
}

int sdr_phy_worker_start_on(int core)
{
	if (started) return core == phy_core ? 0 : -EBUSY;
	/* Create both semaphores here: created on first use from two cores, one side would sleep a tick mid hand-over. */
	(void)sdr_sem_try(&phy_start);
	(void)sdr_sem_try(&phy_done);
	int ret = sdr_task_start_pinned(&phy_thread, phy_stack, PHY_STACK_BYTES, phy_worker,
					SDR_TASK_PRIO_WORKER, core, "phy");

	if (ret != 0) return ret;
	phy_core = core;
	started = true;
	return 0;
}

int sdr_phy_worker_start(void)
{
	return started ? 0 : sdr_phy_worker_start_on(PHY_WORKER_CORE_DEFAULT);
}

void sdr_phy_worker_submit(void (*fn)(void *), void *arg)
{
	phy_job = fn;
	phy_arg = arg;
	job_pending = true;
	sdr_sem_give(&phy_start);
}

bool sdr_phy_worker_submit_if_idle(void (*fn)(void *), void *arg)
{
	if (!started || job_pending) return false;
	sdr_phy_worker_submit(fn, arg);
	return true;
}

void sdr_phy_worker_join(void)
{
	sdr_sem_take(&phy_done);
	job_pending = false;
}

bool sdr_phy_worker_try_join(void)
{
	if (sdr_sem_try(&phy_done) != 0) return false;
	job_pending = false;
	return true;
}
