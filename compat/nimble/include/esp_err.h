/* SPDX-License-Identifier: BSD-2-Clause */
/* ESP-IDF's error type and its check, as far as programs for NimBLE use them. */
#ifndef BTSHARE_ESP_ERR_H
#define BTSHARE_ESP_ERR_H

#include <stdio.h>
#include <stdlib.h>

typedef int esp_err_t;
#define ESP_OK		0
#define ESP_FAIL	-1
#define ESP_ERROR_CHECK(x) do { \
	esp_err_t esp_rc_ = (x); \
	if (esp_rc_ != ESP_OK) { fprintf(stderr, "ESP_ERROR_CHECK failed: %d (%s:%d)\n", esp_rc_, __FILE__, __LINE__); abort(); } \
} while (0)

#endif
