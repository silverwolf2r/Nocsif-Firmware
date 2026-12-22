#pragma once
#include "host_shim.h"

int32_t   nocsif_settings_get_i32(const char *key, int32_t dflt);
esp_err_t nocsif_settings_set_i32(const char *key, int32_t val);
