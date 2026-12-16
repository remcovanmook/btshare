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
| `forget(address)` | Removes a pairing. |

Each of the first five returns an `Item`. Dropping it removes what was added, so keep it for as long as it should last. An item cannot outlive its adapter.

A channel is an `OwnedFd`: `File::from(fd)` reads and writes it. It does not block.

## One thread

The library starts no threads. The closures that a program gives are called from `dispatch`, and so from `run`. An `Adapter` is not `Send`: it stays on the thread that joined it. In a loop of your own, wait for `fd()` to be readable and call `dispatch()`.

Closures are `'static`, so what they share with the rest of the program goes in an `Rc<RefCell<...>>`.

## Building

From a checkout of the repository the crate finds the C sources by itself. `BTSHARE_SRC` names another checkout. For another target the `cc` crate needs a C compiler for it, for example `CC_aarch64_unknown_linux_musl`.

## Tests

`make check-rust`, from the top of the repository, runs the tests that need no Bluetooth. One of them compares the crate's description of the library's structures with what the C compiler says. `examples/demo.rs` uses every part of the crate against a real adapter.
