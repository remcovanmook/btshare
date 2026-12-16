/* SPDX-License-Identifier: BSD-2-Clause */
/*
 * What an ESP-IDF project sets with menuconfig, for a build on Linux with btshare. A program's
 * own settings (CONFIG_EXAMPLE_... in Espressif's examples) are given on the compiler's command
 * line.
 */
#ifndef BTSHARE_BLUEDROID_SDKCONFIG_H
#define BTSHARE_BLUEDROID_SDKCONFIG_H

#define CONFIG_BT_ENABLED 1
#define CONFIG_BT_BLUEDROID_ENABLED 1
#define CONFIG_BT_BLE_ENABLED 1
#define CONFIG_BT_BLE_42_FEATURES_SUPPORTED 1
#define CONFIG_BT_GATTS_ENABLE 1
#define CONFIG_BT_BLE_SMP_ENABLE 1

/* Bluedroid's headers ask for these, which its own internal headers define on an ESP32 */
#ifndef TRUE
#define TRUE 1
#endif
#ifndef FALSE
#define FALSE 0
#endif
#define BLE_42_FEATURE_SUPPORT TRUE
#define BLE_50_FEATURE_SUPPORT FALSE
#define SMP_INCLUDED TRUE

#endif
