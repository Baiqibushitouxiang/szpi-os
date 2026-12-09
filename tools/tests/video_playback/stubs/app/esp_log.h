#pragma once
#include <assert.h>
void host_log(const char *, ...);
#define ESP_LOGI(t,...) ((void)(t),host_log(__VA_ARGS__))
#define ESP_LOGW(t,...) ((void)(t),host_log(__VA_ARGS__))
#define ESP_ERROR_CHECK(e) assert((e)==ESP_OK)
