/* SPDX-License-Identifier: BSD-2-Clause */
/*
 * On an ESP32 the NimBLE host runs in a FreeRTOS task of its own. Here there is one thread: the
 * task's function is called after app_main() has returned (src/esp.c).
 */
#ifndef BTSHARE_NIMBLE_PORT_FREERTOS_H
#define BTSHARE_NIMBLE_PORT_FREERTOS_H

void nimble_port_freertos_init(void (*host_task)(void *param));
void nimble_port_freertos_deinit(void);

#endif
