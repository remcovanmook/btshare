# btshare

btshare is a C library that lets several programs use one Bluetooth adapter on Linux at the same time, without bluetoothd, D-Bus or any other program in charge.

The kernel already lets programs share most of an adapter. What is missing is a set of rules, and a place where programs can see each other's claims. btshare supplies both: the rules are in the library, and the claims are files in `/run/btshare`. [docs/DESIGN.md](docs/DESIGN.md) describes how the kernel behaves, the rules, and how the library works.

## State

The library is young. It has been tested on one kernel and one adapter, with two more adapters on a second machine as the other end. It can:

- **Join** an adapter: switch it on, load the stored pairing keys into the kernel, and clean up after programs that exited without leaving.
- **Advertise.** Each program gets a slot of its own, and the library keeps the advertisement on air.
- **Scan**, by listening all the time or by asking devices actively. Any number of programs can scan at once.
- **Listen** on an L2CAP PSM or an RFCOMM channel, and **connect** to another device. The library brings the link up before it asks for a channel, because a request sent as the link comes up can be lost.
- **Pair**: open a window in which other devices can pair with the machine, or pair with a device before connecting to it. The keys are stored in one place for all programs. A program can ask what keys a device has, can be asked before a new key is stored, and can forget a device. A program that runs as root can also give a device a key that was not made in a pairing.
- **Offer RFCOMM services** that other devices can find (SDP), and **GATT services**. One of the programs answers for all of them, and another takes over when it goes.
- **End a link nobody uses.** Each use of a device is recorded, also for a socket of the program's own, and the link is ended with the last one.
- **Be a GATT client**: connect to another device's GATT server, read what it has, and read, write and subscribe.
- **Work without root**, for the members of one group, through a small helper.

It can be used from C, and from Python, Lua, Go, Rust, Node.js and MicroPython (see "Other languages" below). btclient, the small console client of [bt-console](https://github.com/remcovanmook/bt-console), uses it.

The "Limits" section of [docs/DESIGN.md](docs/DESIGN.md) lists what is not built, not tested and still to decide.

## Building

```bash
make
make check
```

`make` builds `libbtshare.a`, `libbtshare.so.0`, the `btshare` tool and `btshare-helper`. `make check` runs the tests, which need no Bluetooth adapter. The code is Linux only.

Every push and pull request is built and tested on GitHub: with gcc and clang, with the address and undefined-behaviour sanitizers, with kinds of item left out (`make check-small`), with a short run of the fuzz targets (`make fuzz`), the modules for Python, Lua, Go, Rust and Node (`make check-python` and so on), and cross-compiled for five architectures. None of that needs Bluetooth. What needs an adapter is tested by hand; [docs/TESTING.md](docs/TESTING.md) says what was.

## Trying it

```bash
sudo ./btshare join myprogram hci0
```

This joins the adapter under the name `myprogram` and stays until interrupted. In another terminal:

```bash
sudo ./btshare status
```

This lists the programs that have joined each adapter and what they have claimed.

To advertise a name, and accept connections:

```bash
sudo ./btshare advertise myprogram hci0 my-name connectable
```

To print the devices nearby, asking each for its name:

```bash
sudo ./btshare scan myscanner hci0 active
```

The tool can also listen, connect, open a pairing window and offer a GATT service. `./btshare` without arguments lists its commands.

A join is refused on an adapter that bluetoothd or `btconsole serve` manages, because those programs do not follow btshare's rules. The check looks for their SDP server, so it does not notice a bluetoothd that is set to LE only.

## Without root

`make install` installs the library, the tool and `btshare-helper`. The helper is installed setuid root and executable by the group `bluetooth`:

```bash
sudo make install GROUP=bluetooth
```

A member of that group can then join an adapter without `sudo`. The helper opens the kernel's management socket for the program and loads the keys. The key files stay readable by root only. [docs/DESIGN.md](docs/DESIGN.md) explains why it is done this way.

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

## Other languages

`make` also builds a shared library, `libbtshare.so.0`, which exports the calls of `btshare.h` and nothing else, and `btshare.pc` for pkg-config.

- **Python**: [bindings/python](bindings/python/README.md). It loads the shared library; nothing is compiled. It includes a backend for [bleak](https://github.com/hbldh/bleak), so that programs written for bleak run without bluetoothd.
- **Lua**: [bindings/lua](bindings/lua/README.md). A Lua 5.4 module that holds the library.
- **Go**: [bindings/go](bindings/go/README.md). A cgo package with the library compiled in.
- **Rust**: [bindings/rust](bindings/rust/README.md). A crate with the library compiled in.
- **Node.js**: [bindings/node](bindings/node/README.md). An addon that holds the library.
- **MicroPython**: [bindings/micropython](bindings/micropython/README.md). A C module that is built into MicroPython, for its ports that run on Linux.

None of them is published to a package registry yet: they are used from a checkout of this repository.

## Programs written for other stacks

A program written for NimBLE or for ESP-IDF's Bluedroid API can be built for Linux on a shared
adapter without changes to its source. `compat/` has a layer for each: see
[compat/README.md](compat/README.md). Each has the LE peripheral (advertising, a GATT server,
pairing) and scanning, and is checked by building that stack's own examples as they are.

## Licence

BSD-2-Clause; see [LICENSE](LICENSE). Parts of the code come from [bt-console](https://github.com/remcovanmook/bt-console), by the same author, and are under this licence here.
