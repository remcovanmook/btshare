/* SPDX-License-Identifier: BSD-2-Clause */
/* ESP-IDF's logging, to the terminal. */
#ifndef BTSHARE_ESP_LOG_H
#define BTSHARE_ESP_LOG_H

#include "esp_err.h"

#define ESP_LOG_(level, tag, ...) do { printf("%s (%s) ", level, tag); printf(__VA_ARGS__); printf("\n"); fflush(stdout); } while (0)
#define ESP_LOGE(tag, ...) ESP_LOG_("E", tag, __VA_ARGS__)
#define ESP_LOGW(tag, ...) ESP_LOG_("W", tag, __VA_ARGS__)
#define ESP_LOGI(tag, ...) ESP_LOG_("I", tag, __VA_ARGS__)
#define ESP_LOGD(tag, ...) do { } while (0)
#define ESP_LOGV(tag, ...) do { } while (0)

#endif
