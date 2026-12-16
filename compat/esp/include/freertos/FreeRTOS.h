/* SPDX-License-Identifier: BSD-2-Clause */
/*
 * FreeRTOS, as far as a program needs it to wait: a tick is a millisecond. There are no tasks:
 * a program on Linux has one thread, and the Bluetooth layer runs in it.
 */
#ifndef BTSHARE_FREERTOS_H
#define BTSHARE_FREERTOS_H

#include <stdint.h>

typedef uint32_t TickType_t;
#define portTICK_PERIOD_MS	1
#define portMAX_DELAY		0xffffffffu
#define pdMS_TO_TICKS(ms)	((TickType_t)(ms))
#define pdTRUE			1
#define pdFALSE			0

#endif
