# btshare

btshare is a C library that lets several programs use one Bluetooth adapter on Linux at the same time, without bluetoothd, D-Bus or any other program in charge.

The kernel already lets programs share most of an adapter. What is missing is a set of rules, and a place where programs can see each other's claims. btshare supplies both: the rules are in the library, and the claims are files in `/run/btshare`. [docs/DESIGN.md](docs/DESIGN.md) describes the kernel's behaviour as tested, the rules, and the design.

## State

This is the start. The library can join an adapter and leave it:

- **Join** switches the adapter on, loads the stored pairing keys into the kernel, and cleans up after programs that exited without leaving.
- **Leave** removes what the program claimed.

Advertising, scanning, listening, connecting, SDP and GATT are designed but not built.

## Building

```bash
make
make check
```

`make` builds `libbtshare.a` and the `btshare` tool. `make check` runs the tests, which need no Bluetooth adapter. The code is Linux only.

## Trying it

```bash
sudo ./btshare join myprogram hci0
```

This joins the adapter under the name `myprogram` and stays until interrupted. In another terminal:

```bash
sudo ./btshare status
```

This lists the programs that have joined each adapter and what they have claimed.

A join needs root. Do not use it on an adapter that bluetoothd manages. bluetoothd does not follow btshare's rules, and nothing in btshare checks for it yet.

## Using the library

```c
#include <btshare.h>

struct bts_config config = { .name = "myprogram", .adapter = "hci0" };
struct bts *b = bts_join(&config);

if (!b) {
	fprintf(stderr, "%s\n", bts_why());
	return 1;
}
/* add bts_fd(b) to the poll loop; call bts_dispatch(b) when it is readable */
bts_leave(b);
```

[include/btshare.h](include/btshare.h) documents each call.

## Licence

BSD-2-Clause; see [LICENSE](LICENSE). Parts of the code come from [bt-console](https://github.com/remcovanmook/bt-console), by the same author, and are under this licence here.
