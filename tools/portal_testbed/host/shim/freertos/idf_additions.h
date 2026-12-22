#pragma once
#include "freertos/task.h"

/* Runs the task to completion inline (the harness is single-threaded). */
BaseType_t xTaskCreateWithCaps(TaskFunction_t fn, const char *name, uint32_t stack, void *arg,
                               UBaseType_t prio, TaskHandle_t *out, uint32_t caps);
void       vTaskDeleteWithCaps(TaskHandle_t t);
