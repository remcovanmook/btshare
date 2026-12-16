# NimBLE on btshare

Programs written for the NimBLE host, as on an ESP32, built for Linux on a shared adapter. The
program's source does not change: it is compiled against NimBLE's own headers, and this layer
provides the functions behind them with btshare.

The check for this is Espressif's `bleprph` example from ESP-IDF. Its sources are built as they
are, and the result advertises, serves its characteristic, notifies, and reports connections.

## Building

```
make                # in the top directory: libbtshare.a
cd compat/nimble
make                # fetches the headers, builds libbtshare-nimble.a
make bleprph        # Espressif's example, as the check
sudo ./bleprph
```

`compat/fetch.sh` fetches NimBLE as ESP-IDF v6.1.1 uses it, and the few directories of ESP-IDF
that are needed, into `compat/upstream/`. Both are licensed under Apache-2.0. Nothing of them is copied into
btshare.

A program of your own is built the same way as the example in the `Makefile`: with the include
paths of `INC`, and linked with `libbtshare-nimble.a` and `libbtshare.a`. The layer has the
`main()`: it calls the program's `app_main()` and then runs the host task that the program gave to
`nimble_port_freertos_init()`.

Two environment variables choose what an ESP32 has no choice in:

- `BTSHARE_ADAPTER`: the adapter, as `hci1` or by its address. Without it, the first one.
- `BTSHARE_NAME`: the name the other programs on the adapter know this one by. Without it, the
  name of the program's file.

## What is there

- Advertising: `ble_gap_adv_set_fields`, `ble_gap_adv_rsp_set_fields`, `ble_gap_adv_set_data`,
  `ble_gap_adv_rsp_set_data`, `ble_gap_adv_start`, `ble_gap_adv_stop`, `ble_gap_adv_active`.
- A GATT server: `ble_gatts_count_cfg`, `ble_gatts_add_svcs`, the access function for reads and
  writes, `ble_gatts_chr_updated`, `ble_gatts_notify`, `ble_gatts_notify_custom`,
  `ble_gatts_indicate`, `ble_gatts_indicate_custom`, and the registration callback.
- Events to the function given to `ble_gap_adv_start`: connect, disconnect, subscribe,
  encryption change, advertising complete.
- Scanning: `ble_gap_disc`, `ble_gap_disc_cancel`, `ble_gap_disc_active`, with the discovery
  and discovery-complete events.
- Connections: `ble_gap_conn_find`, `ble_gap_conn_find_by_addr`, `ble_att_mtu`.
- Pairing: a device can pair when `ble_hs_cfg.sm_bonding` is set or a characteristic asks for
  encryption. btshare keeps the keys; `ble_store_util_delete_peer` forgets a device.
- The values in `os_mbuf`s: `os_mbuf_append`, `os_mbuf_copydata`, `ble_hs_mbuf_to_flat`,
  `ble_hs_mbuf_from_flat`, `ble_hs_mbuf_att_pkt`.
- `ble_uuid_cmp`, `ble_uuid_to_str`, `ble_uuid_u16`, `ble_hs_id_infer_auto`,
  `ble_hs_id_copy_addr`, `ble_hs_util_ensure_addr`, `ble_hs_synced`, and the `nimble_port_`
  functions.
- From ESP-IDF: `esp_err.h`, `esp_log.h`, `nvs_flash.h` and `sdkconfig.h`, as far as a NimBLE
  program uses them.

A function that is not there fails at link time, with its name.

## What is different on a shared adapter

- **The adapter's address.** The program gets the adapter's own public address. A random
  address of the program's own is not set.
- **Ending a connection.** `ble_gap_terminate` returns `BLE_HS_ENOTSUP`. Other programs may be
  using the link, and btshare does not end one.
- **Connections.** A connect event is given for a device that connects while this program
  advertises. The adapter does not say which program's advertisement a device answered, so
  when two programs advertise, both see the device.
- **Notifications go to every subscriber.** The connection that `ble_gatts_notify_custom` is
  given is not used.
- **Indications are sent as notifications.** A characteristic that indicates is offered as one
  that notifies.
- **Descriptors of the program's own are not served.** The one that devices subscribe with is
  there.
- **Handles.** A service's handles are known only when the host runs, as in NimBLE, and they
  follow from the program's name.
- **Pairing is "just works".** No passkey is shown, asked for or compared, and
  `ble_sm_inject_io` returns `BLE_HS_ENOTSUP`.
- **The packet size.** `ble_att_mtu` says 23, which every link can carry. The real size is not
  told to the program.
- **The device's name service.** The GAP and GATT services are served by whichever program
  serves GATT on the adapter. `ble_svc_gap_device_name_set` keeps the name for the program
  itself.
- **One thread.** Everything runs from `nimble_port_run()`. FreeRTOS tasks and timers are not
  there; a program that notifies from a task of its own has to do that another way.

## What is not there

The central role beyond scanning (`ble_gap_connect` and the `ble_gattc_` functions), L2CAP
channels (`ble_l2cap_`), extended and periodic advertising, mesh, and the services that NimBLE
brings (battery, device information and the others): a program adds those with
`ble_gatts_add_svcs` itself.
