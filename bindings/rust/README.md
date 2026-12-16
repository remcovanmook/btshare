# btshare for Rust

A Rust crate for [btshare](https://github.com/remcovanmook/btshare): several programs on one Bluetooth adapter on Linux, with no bluetoothd and no D-Bus.

The crate's build compiles the C library in, so a Rust program needs no library installed. It needs a C compiler at build time, and Rust 1.77 or newer.

```rust
use std::time::Duration;
use btshare::{Adapter, Advert, Config, Scan};

let bt = Adapter::join(Config { name: "myprogram", adapter: Some("hci0"), ..Default::default() })?;
let _advert = bt.advertise(Advert { name: "my-name", connectable: true, ..Default::default() })?;
let _scan = bt.scan(Scan { active: true, ..Default::default() }, |d| {
    println!("{} {} {:?}", d.address, d.rssi, d.name());
})?;
bt.run(Some(Duration::from_secs(10)), || false)?;
```

## What there is

| Call | What it does |
|---|---|
| `Adapter::join(Config)` | Joins an adapter. It is left when the `Adapter` is dropped. |
| `advertise(Advert)` | Adds an advertisement. |
| `scan(Scan, found)` | Calls the closure for each device heard. |
| `listen(Listen, accepted)` | Listens on an L2CAP PSM or an RFCOMM channel. The closure gets each connection. |
| `gatt_service(&Uuid, Vec<Characteristic>)` | Offers a GATT service. `Item::notify` sends a new value. |
| `pairing_window(seconds, allow, paired)` | Lets other devices pair with this machine. |
| `connect(Target, done)` and `connect_wait(Target, timeout)` | Open a channel to a device, with a pairing first if asked. |
| `gatt_connect(GattTarget, done)` and `gatt_connect_wait(GattTarget, timeout)` | Connect to a device's GATT server and give a `GattClient`. |
| `disconnect(channel)` | Closes a channel and ends the device's link when no program uses it any more. |
| `forget(address)` | Removes a pairing. |

Each of the first five returns an `Item`. Dropping it removes what was added, so keep it for as long as it should last. An item cannot outlive its adapter.

A channel is an `OwnedFd`: `File::from(fd)` reads and writes it. It does not block. Close it with `adapter.disconnect(channel)`, which also takes a `File`. Dropping it closes the channel as well, but the library then keeps its record of the channel until the adapter is left, and the link to the device stays up for as long.

## The GATT client

`gatt_connect` connects to another device's GATT server and reads what the device has. Its closure is called when that is done, with a `GattClient` or with the reason why there is none. `gatt_connect_wait` does the same and returns the client.

```rust
use btshare::GattTarget;

let client = bt.gatt_connect_wait(GattTarget { address: "AA:BB:CC:DD:EE:FF", ..Default::default() }, Duration::from_secs(40))?;
for c in client.characteristics() {
    println!("{:#06x} {} in service {}", c.handle, c.uuid, c.service_uuid);
}
client.on_notify(|handle, data| println!("{handle:#06x} is now {data:?}"));
client.read(0x0003, |value| println!("{value:?}"))?;
client.write(0x0010, b"hello", true, |result| println!("{result:?}"))?;
client.subscribe(0x0012, true, |result| println!("{result:?}"))?;
bt.run(Some(Duration::from_secs(6)), || false)?;
client.close();
```

`characteristics()` lists every characteristic with its handle, its properties, its UUID and the service it is in. `descriptors()` lists the descriptors, and `mtu()` gives the size of a packet. `read`, `write` and `subscribe` take the handle of a characteristic. A descriptor is read and written by its handle in the same way.

Each of these three calls takes a closure that hears the result later, from `dispatch`. The result is `Ok`, or `GattError::Device` with the error code that the device gave, or `GattError::Disconnected` when the connection went before the answer came. The call itself returns an error when the request could not be made at all.

`on_notify` sets the closure that hears notifications, and `on_disconnect` sets the one that hears that the device has gone. The connection is closed by `close()`, and also when the `GattClient` is dropped, so keep the client for as long as the connection should last. After the connection has ended, `read`, `write` and `subscribe` return an error with errno `ENOTCONN`. A program that keeps the client in an `Rc` and uses it inside its own `on_notify` closure should call `close()` when it is done, because that client is not dropped by itself.

## One thread

The library starts no threads. The closures that a program gives are called from `dispatch`, and so from `run`. An `Adapter` is not `Send`: it stays on the thread that joined it. In a loop of your own, wait for `fd()` to be readable and call `dispatch()`.

Closures are `'static`, so what they share with the rest of the program goes in an `Rc<RefCell<...>>`.

## Building

From a checkout of the repository the crate finds the C sources by itself. `BTSHARE_SRC` names another checkout. For another target the `cc` crate needs a C compiler for it, for example `CC_aarch64_unknown_linux_musl`.

## Tests

`make check-rust`, from the top of the repository, runs the tests that need no Bluetooth. One of them compares the crate's description of the library's structures with what the C compiler says. `examples/demo.rs` uses every part of the crate against a real adapter. `demo gattc ADAPTER ADDRESS` is its GATT client: it prints what the device has, reads every characteristic that can be read, and prints notifications for six seconds.
