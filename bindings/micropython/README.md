# btshare for MicroPython

A C module for the ports of MicroPython that run on Linux, such as the Unix port. It is built into
MicroPython itself: MicroPython has no way to load a C library when it runs.

```
make                            # in the top directory: libbtshare.a
cd bindings/micropython
make                            # fetches MicroPython, builds ./micropython with the module in it
make check                      # what can be checked without a Bluetooth adapter
sudo ./micropython demo.py hci0 AA:BB:CC:DD:EE:FF
```

`make` fetches MicroPython v1.29.0 into `upstream/` and builds its Unix port. MicroPython is
licensed under MIT. For a build of your own, give MicroPython's `make` this directory as
`USER_C_MODULES`, and build `libbtshare.a` first; `btshare/micropython.mk` links it in.

## Using it

```python
import select, btshare

bt = btshare.join("my-program", "hci0")
bt.advertise(b"\x05\x09name", connectable=True)
service = bt.gatt(b"\x18\x0f", [(b"\x2a\x19", btshare.READ | btshare.NOTIFY)],
                  read=lambda chrc, address: b"\x64")

poller = select.poll()
poller.register(bt.fd(), select.POLLIN)
while True:
    poller.poll(1000)
    bt.dispatch()               # the functions given above are called from here
```

The module has no loop of its own. `fd()` gives one file descriptor to wait on, and `dispatch()`
does the library's work and calls the program's functions. A function that raises has its error
printed, and the loop goes on.

UUIDs and advertising data are `bytes`. A UUID is 2 or 16 bytes, as it is written.

| Call | What it does |
|---|---|
| `btshare.join(name, adapter=None)` | Joins an adapter and gives the `Adapter`. |
| `bt.fd()`, `bt.dispatch()`, `bt.address()`, `bt.leave()` | The event loop, the adapter's address, and leaving. |
| `bt.advertise(data, scan_rsp=None, connectable=False, discoverable=True, min_ms=0, max_ms=0)` | An advertisement. |
| `bt.scan(found, active=False, ad_type=0, value=None, repeat_ms=0)` | A scan: `found(address, random, rssi, connectable, data)`. |
| `bt.listen(transport, accepted, number=0, encrypted=False, service_uuid=None, service_name=None)` | A listener: `accepted(fd, address)`. `transport` is `btshare.L2CAP` or `btshare.RFCOMM`. |
| `bt.connect(address, transport, number, done, encrypted=False, pair=False, random=False)` | A channel to a device: `done(fd, why)`, with `fd` `None` when it failed. |
| `bt.disconnect(fd)` | Closes a channel, and ends the device's link when nobody uses it. |
| `btshare.read(fd, n)`, `btshare.write(fd, data)` | Read from and write to a channel. `read` gives `None` when there is nothing now. |
| `bt.pairing(seconds=0, paired=None, discoverable=False)` | A pairing window: `paired(address, ok)`. |
| `bt.gatt(uuid, characteristics, read=None, write=None, subscribed=None)` | A GATT service. A characteristic is `(uuid, properties)` or `(uuid, properties, encrypted)`. `read(chrc, address)` gives the value, `write(chrc, address, data)` refuses with `False`, `subscribed(chrc, address, on)`. |
| `item.notify(chrc, data, address=None)` | A new value to the devices that subscribed, or to one. |
| `item.remove()`, `item.state()`, `item.number()` | Every call above that adds something gives an item. |
| `bt.gatt_connect(address, connected, notified=None, disconnected=None, encrypted=False, pair=False, random=False)` | A GATT client: `connected(client, why)`, `notified(handle, data)`. |
| `client.characteristics()`, `client.descriptors()`, `client.mtu()` | What the device has: tuples of `(handle, properties, uuid, service uuid, service handle)` and `(handle, characteristic handle, uuid)`. |
| `client.read(handle, done)`, `client.write(handle, data, done=None, answer=True)`, `client.subscribe(handle, on=True, done=None)`, `client.close()` | `done(status, data)` for a read, `done(status)` otherwise: 0, the device's error code, or -1 when the connection has gone. |
| `bt.keys(address)`, `bt.forget(address)` | What keys a device has, as `(classic, le)` with each `(present, authenticated, secure_connections, size)`; and removing them. |

## What is not there

The events of the adapter and of links, the function that is asked before a key is stored, the
record of a socket of the program's own (`bts_use`), and the LE connection interval.

## Tested

On a real adapter, with MicroPython's Unix port on x86-64: the GATT client in `demo.py` read a
device's table with its descriptors, read its values and got its notifications. The other calls
compile and are not tested on an adapter.
