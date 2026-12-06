#pragma once
#include <stdio.h>
#define ESP_LOGW(tag, ...) do { (void)(tag); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } while (0)
#define ESP_LOGE ESP_LOGW
#define ESP_LOGI ESP_LOGW
#define esp_err_to_name(e) ((void)(e), "mock")
