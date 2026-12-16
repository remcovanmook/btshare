/* SPDX-License-Identifier: BSD-2-Clause */
#ifndef BTSHARE_FREERTOS_TASK_H
#define BTSHARE_FREERTOS_TASK_H
#include "freertos/FreeRTOS.h"
/* Wait: the Bluetooth layer goes on with its work meanwhile, where it has this function. */
void vTaskDelay(TickType_t ticks);
#endif
