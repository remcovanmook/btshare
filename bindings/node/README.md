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
| `bt.gattConnect({ address, random, encrypted, pair })` | Connects to a device's GATT server: a promise of the client. |
| `bt.forget(address)` | Removes a pairing. |

The first six return an item, with `remove()`, `state`, `number`, and `notify(index, data)` for a GATT service.

## Channels

A Bluetooth socket is not one that Node's `net` module takes, so the module has a `Channel` of its own: it emits `'data'` with each Buffer that comes and `'close'` when the other side has closed, and has `write(data)` and `close()`.

## A GATT client

`bt.gattConnect()` connects to another device's GATT server and reads what the device has. It returns a promise of a `GattClient`, which is rejected when the connection cannot be made. The kernel lets one program at a time be the GATT client of a device, so a second one is refused with errno 16 (`EBUSY`).

```js
const client = await bt.gattConnect({ address: 'AA:BB:CC:DD:EE:FF' })
for (const c of client.characteristics) console.log(c.handle, c.uuid, c.properties, c.serviceUuid)

client.on('notify', (handle, data) => console.log(handle, data))
client.on('disconnect', () => console.log('the device has gone'))

const value = await client.read(3)
await client.write(3, 'hello')
await client.subscribe(5)
client.close()
```

The client has `characteristics`, a list of objects with `handle`, `properties`, `uuid`, `serviceUuid` and `serviceHandle`, and `descriptors`, a list of objects with `handle`, `characteristic` (the handle of the characteristic it belongs to) and `uuid`. A UUID is a string of all 128 bits in lower case. The properties are a number as the device gives it, and `btshare.properties` has the bits it is made of: `read`, `writeNoAnswer`, `write`, `notify` and `indicate`. `client.mtu` is the size of a packet on this connection, and `client.connected` tells whether the connection is still there.

`read(handle)`, `write(handle, data, withAnswer)` and `subscribe(handle, on)` name a characteristic or a descriptor by its handle, and each returns a promise. `read` gives a Buffer. `write` waits for the device's answer unless `withAnswer` is `false`; without an answer the data has to fit in one packet, which is `mtu - 3` bytes. `subscribe` asks for a characteristic's notifications, or stops them when `on` is `false`. When the device refuses, the promise is rejected with an `Error` that has the device's ATT error code in `.status`. When the connection has gone, `.status` is -1.

The client emits `'notify'` with the handle and a Buffer for each notification, and `'disconnect'` when the connection has gone from the other side. `close()` ends the connection from this side, and `'disconnect'` is not emitted then. After either, `read`, `write` and `subscribe` are rejected, and a second `close()` does nothing.

## The event loop

The module watches the library in Node's own event loop. Your functions are called from there, like any other callback. While there are items or connections under way, the program does not end; when the last one is removed, it can. A GATT client keeps the program running in the same way, until it is closed or the device has disconnected.

A `read` or `write` function of a characteristic that throws refuses the request. `read` returns a Buffer or a string, at once: it cannot be asynchronous, because the device is waiting for the answer.

## Errors

A call that fails throws an `Error` with the library's own words and `.errno`. A join next to bluetoothd has errno 98 (`EADDRINUSE`).

## Tests

`make check-node`, from the top of the repository, runs the tests that need no Bluetooth. `examples/demo.js` uses every part of the module against a real adapter.
