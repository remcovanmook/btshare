# Bluedroid on btshare

Programs written for ESP-IDF's Bluedroid API (`esp_ble_gap_`, `esp_ble_gatts_`), built for Linux
on a shared adapter. The program's source does not change: it is compiled against ESP-IDF's own
headers, and this layer provides the functions behind them with btshare.

The checks for this are three of Espressif's examples from ESP-IDF, built as they are:
`gatt_server`, which builds its services call by call, `gatt_server_service_table`, which gives
a table, and `gatt_security_server`, which asks for bonding and encrypted characteristics.

## Building

```
make                # in the top directory: libbtshare.a
cd compat/bluedroid
make                # fetches the headers, builds libbtshare-bluedroid.a
make check          # Espressif's examples: gatt_server, gatt_table, gatt_security
sudo ./gatt_server
```

`compat/fetch.sh` fetches the directories of ESP-IDF v6.1.1 that are needed into
`compat/upstream/`. ESP-IDF is licensed under Apache-2.0. Nothing of it is copied into btshare.

A program of your own is built the same way as the examples in the `Makefile`: with the include
paths of `INC`, and linked with `libbtshare-bluedroid.a` and `libbtshare.a`. The layer has the
`main()`: it calls the program's `app_main()` and then gives the events.

Two environment variables choose what an ESP32 has no choice in:

- `BTSHARE_ADAPTER`: the adapter, as `hci1` or by its address. Without it, the first one.
- `BTSHARE_NAME`: the name the other programs on the adapter know this one by. Without it, the
  name of the program's file.

## What is there

- The start: `esp_bt_controller_init`, `esp_bt_controller_enable` and the others of the
  controller, which do nothing here; `esp_bluedroid_init`, `esp_bluedroid_init_with_cfg`,
  `esp_bluedroid_enable`, which joins the adapter, `esp_bluedroid_disable`,
  `esp_bluedroid_deinit`, `esp_bluedroid_get_status`, `esp_bt_dev_get_address`.
- Advertising: `esp_ble_gap_config_adv_data`, `esp_ble_gap_config_adv_data_raw`,
  `esp_ble_gap_config_scan_rsp_data_raw`, `esp_ble_gap_start_advertising`,
  `esp_ble_gap_stop_advertising`, `esp_ble_gap_set_device_name`, each with its event.
- A GATT server: `esp_ble_gatts_app_register`, `esp_ble_gatts_create_service`,
  `esp_ble_gatts_add_char`, `esp_ble_gatts_add_char_descr`, `esp_ble_gatts_start_service`,
  `esp_ble_gatts_stop_service`, `esp_ble_gatts_create_attr_tab`,
  `esp_ble_gatts_get_attr_value`, `esp_ble_gatts_set_attr_value`,
  `esp_ble_gatts_send_response`, `esp_ble_gatts_send_indicate`, with the read, write, connect,
  disconnect and confirm events. Values that the stack answers itself (`ESP_GATT_AUTO_RSP`)
  and values that the program answers both work.
- Scanning: `esp_ble_gap_set_scan_params`, `esp_ble_gap_start_scanning`,
  `esp_ble_gap_stop_scanning`, `esp_ble_resolve_adv_data`, with the scan result events.
- Pairing: a device can pair when the program asks for bonding with
  `esp_ble_gap_set_security_param`, or a characteristic's permissions ask for encryption. The
  program is told with the authentication-complete event. btshare keeps the keys;
  `esp_ble_remove_bond_device` forgets a device.
- From ESP-IDF: `esp_err.h`, `esp_log.h`, `nvs_flash.h`, `esp_bt.h`, `sdkconfig.h`, and
  `vTaskDelay` from FreeRTOS, as far as such a program uses them.

A function that is not there fails at link time, with its name.

## What is different on a shared adapter

- **Handles.** The program gets the handles that an ESP32 would give it, from 40. They are not
  the handles that other devices see, which btshare gives.
- **Answers are given at once.** A read or a write is given to the program while the device
  waits, and `esp_ble_gatts_send_response` has to be called from within the event. An answer
  that comes later does not reach the device.
- **The descriptor that devices subscribe with** is served by btshare. When a device
  subscribes, the program gets a write of that descriptor, as on an ESP32. Other descriptors are
  kept for the program and are not shown to devices.
- **Notifications go to every subscriber.** The connection that `esp_ble_gatts_send_indicate`
  is given is not used, and an indication is sent as a notification.
- **Connections.** A connect event is given for a device that connects while this program
  advertises. The adapter does not say which program's advertisement a device answered, so
  when two programs advertise, both see the device.
- **The adapter's address.** The program has the adapter's own public address.
  `esp_ble_gap_config_local_privacy` reports success and sets nothing.
- **Ending a connection.** `esp_ble_gap_disconnect` returns `ESP_ERR_NOT_SUPPORTED`. Other
  programs may be using the link, and btshare does not end one.
- **The link's timing.** `esp_ble_gap_update_conn_params` reports success with the values that
  were asked for. The adapter and the other device settle the timing.
- **Pairing is "just works".** No passkey is shown, asked for or compared, and the functions that
  answer one return `ESP_ERR_NOT_SUPPORTED`.
- **The list of bonded devices is empty.** The bonds are the adapter's, kept by btshare, and are
  not this program's alone.
- **Long values.** A value is read and written whole, up to 512 bytes. The program does not get
  prepared writes.
- **One thread.** Events are given from the loop that runs after `app_main()`, and during
  `vTaskDelay`. FreeRTOS tasks and queues are not there.

## What is not there

The GATT client (`esp_ble_gattc_`), classic Bluetooth (`esp_bt_gap_`, `esp_spp_`, A2DP and the
others), extended and periodic advertising, and L2CAP channels.
