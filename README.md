# btshare

btshare is a C library that lets several programs use one Bluetooth adapter on Linux at the same time, without bluetoothd, D-Bus or any other program in charge.

The kernel already lets programs share most of an adapter. What is missing is a set of rules, and a place where programs can see each other's claims. btshare supplies both: the rules are in the library, and the claims are files in `/run/btshare`. [docs/DESIGN.md](docs/DESIGN.md) describes the kernel's behaviour as tested, the rules, and the design.

## State

This is the start. The library can:

- **Join** an adapter: switch it on, load the stored pairing keys into the kernel, and clean up after programs that exited without leaving.
- **Add and remove advertisements.** Each program gets a slot of its own. The library keeps an advertisement on air: it adds it again after a device has connected, after another program removed it, and after the adapter was switched off and on. The program is told when its advertisement is up or down.
- **Add and remove scans.** A scan either listens all the time or asks devices actively, which also gets their names. Any number of programs can scan at once. A program gives a filter and is told of each device once, and again when its data changes.
- **Add and remove listeners**, on an L2CAP PSM or an RFCOMM channel. The program gets each new connection as a socket.
- **Connect** to another device, over an L2CAP PSM, an RFCOMM channel or the GATT channel. The keys are loaded first. A request that the other device lost is made again.
- **Leave**: remove what the program added.
- **Work without root**, for the members of one group, through a small helper.

Pairing, SDP and GATT are designed but not built. Until pairing is, an encrypted channel needs a key that another program stored.

## Building

```bash
make
make check
```

`make` builds `libbtshare.a`, the `btshare` tool and `btshare-helper`. `make check` runs the tests, which need no Bluetooth adapter. The code is Linux only.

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

Do not use btshare on an adapter that bluetoothd manages. bluetoothd does not follow btshare's rules, and nothing in btshare checks for it yet.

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

## Licence

BSD-2-Clause; see [LICENSE](LICENSE). Parts of the code come from [bt-console](https://github.com/remcovanmook/bt-console), by the same author, and are under this licence here.
