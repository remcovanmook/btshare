# btshare for Node.js

A Node.js module for [btshare](https://github.com/remcovanmook/btshare): several programs on one Bluetooth adapter on Linux, with no bluetoothd and no D-Bus.

It is an addon that holds the library, with `index.js` on top. `make` here builds it against Node's headers; it needs a C compiler and no other packages. It needs Node 18 or newer.

```js
const btshare = require('btshare')

const bt = btshare.join({ name: 'myprogram', adapter: 'hci0' })
bt.advertise({ name: 'my-name', connectable: true })
bt.scan({ active: true, found: d => console.log(d.address, d.rssi, d.name) })

const channel = await bt.connect({ address: 'AA:BB:CC:DD:EE:FF', number: 0x80 })
channel.on('data', data => console.log(data))
channel.write('hello')
```

## What there is

| Call | What it does |
|---|---|
| `btshare.join({ name, adapter, onAdapter })` | Joins an adapter. `bt.leave()` leaves it. |
| `bt.advertise({ name or data, connectable, minMs, maxMs })` | Adds an advertisement. |
| `bt.scan({ found, active, uuid })` | Calls `found(device)` for each device heard. |
| `bt.listen({ accepted, transport, number, encrypted, serviceUuid, serviceName })` | Listens. Calls `accepted(channel, address)`. |
| `bt.gattService({ uuid, characteristics })` | Offers a GATT service. |
| `bt.pairingWindow({ seconds, allow, paired })` | Lets other devices pair with this machine. |
| `bt.connect({ address, transport, number, encrypted, pair })` | Opens a channel: a promise of it. |
| `bt.forget(address)` | Removes a pairing. |

The first six return an item, with `remove()`, `state`, `number`, and `notify(index, data)` for a GATT service.

## Channels

A Bluetooth socket is not one that Node's `net` module takes, so the module has a `Channel` of its own: it emits `'data'` with each Buffer that comes and `'close'` when the other side has closed, and has `write(data)` and `close()`.

## The event loop

The module watches the library in Node's own event loop. Your functions are called from there, like any other callback. While there are items or connections under way, the program does not end; when the last one is removed, it can.

A `read` or `write` function of a characteristic that throws refuses the request. `read` returns a Buffer or a string, at once: it cannot be asynchronous, because the device is waiting for the answer.

## Errors

A call that fails throws an `Error` with the library's own words and `.errno`. A join next to bluetoothd has errno 98 (`EADDRINUSE`).

## Tests

`make check-node`, from the top of the repository, runs the tests that need no Bluetooth. `examples/demo.js` uses every part of the module against a real adapter.
