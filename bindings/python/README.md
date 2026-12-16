# btshare for Python

A Python module for [btshare](https://github.com/remcovanmook/btshare): several programs on one Bluetooth adapter on Linux, with no bluetoothd and no D-Bus.

The module loads btshare's shared library, `libbtshare.so.0`, with `ctypes`. Nothing is compiled, and it has no other dependencies. It needs Python 3.8 or newer.

## Installing

Install the library first, from the top of the repository:

```bash
sudo make install
```

Then the module:

```bash
pip install ./bindings/python
```

If the library is somewhere else, set `BTSHARE_LIB` to its file.

A program that joins an adapter needs root, or membership of the group that may run `btshare-helper`. The repository's README explains this.

## Using it

```python
import btshare

with btshare.join("myprogram", adapter="hci0") as bt:
    bt.advertise(name="my-name", connectable=True)
    bt.scan(lambda device: print(device.address, device.rssi, device.name), active=True)
    bt.run(10)
```

`join` returns an adapter. Everything else is a method of it:

| Method | What it does |
|---|---|
| `advertise(data=, name=, connectable=, interval_ms=)` | Adds an advertisement. |
| `scan(found, active=, uuid=)` | Calls `found(device)` for each device heard. |
| `listen(accepted, transport=, number=, encrypted=, service_uuid=)` | Listens on an L2CAP PSM or an RFCOMM channel. Calls `accepted(sock, address)`. |
| `gatt_service(uuid, [Characteristic(...), ...])` | Offers a GATT service. |
| `pairing_window(seconds=, allow=, paired=)` | Lets other devices pair with this machine. |
| `connect(address, done, transport=, number=, encrypted=, pair=)` | Opens a channel. Calls `done(sock, error)`. |
| `forget(address)` | Removes a pairing. |

The first five return an item. `item.remove()` takes it away, `item.state` is `"pending"`, `"up"` or `"down"`, and an item can be used in a `with` statement.

Channels are ordinary Python sockets.

## The event loop

The library starts no threads. It calls your functions from `dispatch()`. There are three ways to get there:

- `bt.run(seconds)` dispatches for a while. `bt.run(until=function)` dispatches until the function returns true.
- In a loop of your own, wait for `bt.fileno()` to be readable and call `bt.dispatch()`.
- With asyncio, call `bt.attach()` once. `await bt.connect_async(address, ...)` then gives the socket.

```python
import asyncio, btshare

async def main():
    with btshare.join("myprogram") as bt:
        bt.attach()
        sock = await bt.connect_async("AA:BB:CC:DD:EE:FF", transport="l2cap", number=0x80)
        sock.send(b"hello")

asyncio.run(main())
```

## A GATT service

```python
from btshare import Characteristic

value = [b"hello"]
service = bt.gatt_service(0xff40, [
    Characteristic(0xff41, read=lambda peer: value[0],
                   write=lambda peer, data: value.__setitem__(0, data)),
    Characteristic(0xff42, notify=True),
])
service.notify(1, b"a new value")   # to the devices that subscribed to the second one
```

A `read` or `write` function that raises refuses the request.

## Errors

A call that fails raises `btshare.BtshareError`, which is an `OSError`: `errno` says what kind of failure it was and the message is the library's own. A join next to bluetoothd fails with `EADDRINUSE`.

## Tests

`make check-python`, from the top of the repository, runs the tests that need no Bluetooth. One of them compares the module's description of the library's structures with what the C compiler says, so that a change in `btshare.h` cannot go unnoticed here.
