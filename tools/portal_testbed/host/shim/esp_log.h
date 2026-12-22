#pragma once
#include "host_shim.h"

#define ESP_LOGE(tag, ...) host_log_line('E', tag, __VA_ARGS__)
#define ESP_LOGW(tag, ...) host_log_line('W', tag, __VA_ARGS__)
#define ESP_LOGI(tag, ...) host_log_line('I', tag, __VA_ARGS__)
#define ESP_LOGD(tag, ...) host_log_line('D', tag, __VA_ARGS__)
#define ESP_LOGV(tag, ...) ((void)0)
