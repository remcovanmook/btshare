# BTstack on btshare

Programs written for BlueKitchen's BTstack, built for Linux on a shared adapter. The program's
source does not change: it is compiled against BTstack's own headers, and this layer provides
the functions behind them with btshare.

The check for this is BTstack's `gatt_counter` example, built as it is, with its attribute
database made from its `.gatt` file by BTstack's own tool.

## BTstack's licence

BTstack is not under an open-source licence. BlueKitchen's licence allows redistribution, use and
modification "solely for personal benefit and not for any commercial purpose"; anything else
needs a licence from BlueKitchen. Nothing of BTstack is in btshare's repository: `fetch.sh`
fetches it for the build. This layer builds some of BTstack's own source files into the
program (see below), and the program's own use of BTstack's headers is under that licence too.
btshare's BSD licence covers only what is in this directory.

## Building

```
make                # in the top directory: libbtshare.a
cd compat/btstack
make                # fetches BTstack, builds libbtshare-btstack.a
make check          # BTstack's example: gatt_counter
sudo ./gatt_counter
```

`compat/fetch.sh` fetches BTstack v1.8.3 into `compat/upstream/`.

A program of your own is built the same way as the example in the `Makefile`: with the include
paths of `INC`, its attribute database made with BTstack's `tool/compile_gatt.py`, and linked
with `libbtshare-btstack.a` and `libbtshare.a`. The layer has the `main()`: it sets up BTstack's
run loop, calls the program's `btstack_main()` and runs the loop.

Two environment variables choose what a BTstack port sets in its code:

- `BTSHARE_ADAPTER`: the adapter, as `hci1` or by its address. Without it, the first one.
- `BTSHARE_NAME`: the name the other programs on the adapter know this one by. Without it, the
  name of the program's file.

## What is there

- BTstack's own sources, built in as they are: the run loop with its timers and data sources
  (`btstack_run_loop.c`, `btstack_run_loop_posix.c`), `btstack_util.c`,
  `btstack_linked_list.c`, `ad_parser.c`, and `att_db.c`, which has the functions that look
  things up in the attribute database and help answer a read.
- The start: `hci_power_control`, which joins the adapter, `hci_add_event_handler`, `l2cap_init`,
  `gap_local_bd_addr`. The program gets `BTSTACK_EVENT_STATE` when the adapter is ready.
- The ATT server: `att_server_init` with the program's database and its read and write
  functions, `att_server_register_packet_handler`, `att_server_register_service_handler`,
  `att_server_notify`, `att_server_indicate`, `att_server_request_can_send_now_event`,
  `att_server_register_can_send_now_callback`, `att_server_request_to_send_notification`,
  `att_server_request_to_send_indication`, `att_server_get_mtu`. Values that the database holds
  are answered from it; the others are asked of the program.
- Events: the LE connection complete events, `HCI_EVENT_DISCONNECTION_COMPLETE`,
  `ATT_EVENT_CONNECTED`, `ATT_EVENT_DISCONNECTED`, `ATT_EVENT_CAN_SEND_NOW`.
- Advertising: `gap_advertisements_set_params`, `gap_advertisements_set_data`,
  `gap_scan_response_set_data`, `gap_advertisements_enable`.
- Scanning: `gap_set_scan_params`, `gap_set_scan_parameters`, `gap_start_scan`,
  `gap_stop_scan`, with `GAP_EVENT_ADVERTISING_REPORT`.
- Pairing: `sm_init`, `sm_set_io_capabilities`, `sm_set_authentication_requirements`,
  `sm_add_event_handler`, `sm_just_works_confirm`. A device can pair when the program asks for
  bonding or a value in the database asks for encryption, and the program gets
  `SM_EVENT_PAIRING_COMPLETE`. btshare keeps the keys; `gap_delete_bonding` forgets a device.

A function that is not there fails at link time, with its name.

## What is different on a shared adapter

- **Handles.** The program works with the handles of its database. They are not the handles
  that other devices see, which btshare gives.
- **The GAP and GATT services** in the program's database are not served from it: whichever
  program serves GATT on the adapter has those.
- **The descriptor that devices subscribe with** is served by btshare. When a device
  subscribes, the program gets a write of that descriptor, as in BTstack. Other descriptors
  are not shown to devices.
- **Notifications go to every subscriber.** The connection that `att_server_notify` is given
  is not used, and an indication is sent as a notification.
- **Security levels.** A value that asks for anything more than nothing is served over an
  encrypted link. Authentication and authorization are not told apart.
- **Connections.** The program is told of a device that connects while it advertises. The
  adapter does not say which program's advertisement a device answered, so when two programs
  advertise, both see the device.
- **Ending a connection.** `gap_disconnect` returns `ERROR_CODE_COMMAND_DISALLOWED`. Other
  programs may be using the link, and btshare does not end one.
- **Pairing is "just works".** No passkey is shown, asked for or compared. The program does not
  get `SM_EVENT_JUST_WORKS_REQUEST`: there is nothing for it to confirm.
- **The packet size.** `att_server_get_mtu` says 23, which every link can carry. The real size
  is not told to the program.
- **Long values.** A value is read and written whole, up to 512 bytes.

## What is not there

The GATT client (`gatt_client_`), the central role beyond scanning (`gap_connect`), classic
Bluetooth (RFCOMM, SDP, the audio profiles), L2CAP channels, extended advertising, mesh, and
BTstack's HCI layer itself: a program that sends HCI commands does not fit.
