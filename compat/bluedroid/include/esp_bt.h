/* SPDX-License-Identifier: BSD-2-Clause */
/*
 * The Bluetooth controller of an ESP32, which a program starts before the host. On Linux the
 * kernel has the controller: these only keep the state that a program may ask for.
 */
#ifndef BTSHARE_ESP_BT_H
#define BTSHARE_ESP_BT_H

#include "esp_err.h"

typedef enum {
	ESP_BT_MODE_IDLE = 0,
	ESP_BT_MODE_BLE = 1,
	ESP_BT_MODE_CLASSIC_BT = 2,
	ESP_BT_MODE_BTDM = 3,
} esp_bt_mode_t;

typedef enum {
	ESP_BT_CONTROLLER_STATUS_IDLE = 0,
	ESP_BT_CONTROLLER_STATUS_INITED,
	ESP_BT_CONTROLLER_STATUS_ENABLED,
} esp_bt_controller_status_t;

typedef struct {
	int unused;
} esp_bt_controller_config_t;

#define BT_CONTROLLER_INIT_CONFIG_DEFAULT() { 0 }

esp_err_t esp_bt_controller_mem_release(esp_bt_mode_t mode);
esp_err_t esp_bt_controller_init(esp_bt_controller_config_t *cfg);
esp_err_t esp_bt_controller_enable(esp_bt_mode_t mode);
esp_err_t esp_bt_controller_disable(void);
esp_err_t esp_bt_controller_deinit(void);
esp_bt_controller_status_t esp_bt_controller_get_status(void);

#endif
