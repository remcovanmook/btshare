/* SPDX-License-Identifier: BSD-2-Clause */
/* ESP-IDF's flash storage, which a NimBLE program starts for its bonds: on Linux btshare keeps the keys. */
#ifndef BTSHARE_NVS_FLASH_H
#define BTSHARE_NVS_FLASH_H

#include "esp_err.h"

#define ESP_ERR_NVS_NO_FREE_PAGES	0x110d
#define ESP_ERR_NVS_NEW_VERSION_FOUND	0x1110
static inline esp_err_t nvs_flash_init(void) { return ESP_OK; }
static inline esp_err_t nvs_flash_erase(void) { return ESP_OK; }

#endif
