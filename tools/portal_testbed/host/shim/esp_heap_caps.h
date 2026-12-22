#pragma once
#include <stdlib.h>
#include "host_shim.h"

#define MALLOC_CAP_SPIRAM    (1u << 10)
#define MALLOC_CAP_INTERNAL  (1u << 11)
#define MALLOC_CAP_8BIT      (1u << 2)
#define heap_caps_malloc(n, caps)     malloc(n)
#define heap_caps_calloc(c, n, caps)  calloc((c), (n))
#define heap_caps_free(p)             free(p)
