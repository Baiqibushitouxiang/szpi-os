#pragma once
void host_log(const char *, ...);
#define ESP_LOGI(t,...) ((void)(t),host_log(__VA_ARGS__))
