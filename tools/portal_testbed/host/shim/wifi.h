#pragma once
#include "host_shim.h"

bool        nocsif_wifi_connected(void);
const char *nocsif_wifi_saved_ssid(void);
const char *nocsif_wifi_gateway_str(void);
void        nocsif_wifi_request_time_resync(void);
