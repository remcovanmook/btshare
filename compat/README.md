# Programs written for other Bluetooth stacks

A program that was written for another Bluetooth stack can run on a shared adapter without
changes to its source. Each directory here has a layer for one stack: the functions that such a
program calls, done with btshare.

| Directory | For programs written for | The check |
|---|---|---|
| `nimble/` | the NimBLE host, as on an ESP32 | ESP-IDF's `bleprph` example |
| `bluedroid/` | ESP-IDF's Bluedroid API | ESP-IDF's `gatt_server`, `gatt_server_service_table` and `gatt_security_server` examples |
| `btstack/` | BlueKitchen's BTstack | BTstack's `gatt_counter` example |

`esp/` has what the two layers for ESP-IDF share: the few headers of ESP-IDF that a Bluetooth
program uses besides Bluetooth.

All three have the same part of their stack: the LE peripheral, which advertises, serves GATT and
lets devices pair, and scanning. None has the stack's GATT client or classic Bluetooth. Each
README lists what is there, and where a shared adapter behaves otherwise than the stack's own.

## How it is built

A layer is compiled against the stack's own headers, so that a program's source fits as it is.
Those headers are not in this repository. `fetch.sh` fetches each stack at a fixed version into
`upstream/`, and each `Makefile` runs it when needed:

```
make                    # in the top directory: libbtshare.a
make check-nimble       # or check-bluedroid, check-btstack
```

NimBLE and ESP-IDF are licensed under Apache-2.0. BTstack has BlueKitchen's own licence, which
allows use for personal benefit only: read `btstack/README.md` before using that layer.

## What the three have in common

- The adapter is chosen with the environment variable `BTSHARE_ADAPTER`, and the program's name
  among the adapter's programs with `BTSHARE_NAME`.
- The layer has the `main()` and calls the program's start function, as the stack's port does.
- Everything runs on one thread.
- The program must be allowed to use the adapter: root, or the helper (see the top README).
