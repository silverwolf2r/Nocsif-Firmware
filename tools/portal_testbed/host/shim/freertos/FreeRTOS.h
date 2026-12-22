#pragma once
#include "host_shim.h"

typedef uint32_t TickType_t;
typedef int      BaseType_t;
typedef unsigned UBaseType_t;
#define pdTRUE   1
#define pdFALSE  0
#define pdPASS   1
#define pdFAIL   0
#define pdMS_TO_TICKS(ms)   ((TickType_t)(ms))
#define portMAX_DELAY       ((TickType_t)0xffffffffu)

typedef struct { int unused; } portMUX_TYPE;
#define portMUX_INITIALIZER_UNLOCKED  { 0 }
#define portENTER_CRITICAL(m)  ((void)(m))
#define portEXIT_CRITICAL(m)   ((void)(m))
