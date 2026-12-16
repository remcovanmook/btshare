# btshare for Lua

A Lua 5.4 module for [btshare](https://github.com/remcovanmook/btshare): several programs on one Bluetooth adapter on Linux, with no bluetoothd and no D-Bus.

`make` here builds `btshare.so`, which holds the library. Put it on `package.cpath`. It needs Lua's headers at build time.

```lua
local btshare = require "btshare"

local bt = assert(btshare.join { name = "myprogram", adapter = "hci0" })
bt:advertise { name = "my-name", connectable = true }
bt:scan { active = true, found = function(device)
  print(device.address, device.rssi, device.name)
end }
bt:run(10)
bt:leave()
```

## What there is

| Call | What it does |
|---|---|
| `btshare.join { name=, adapter=, on_adapter= }` | Joins an adapter. `bt:leave()` leaves it. |
| `bt:advertise { name= or data=, connectable=, min_ms=, max_ms= }` | Adds an advertisement. |
| `bt:scan { found=, active=, uuid= }` | Calls `found(device)` for each device heard. |
| `bt:listen { accepted=, transport=, number=, encrypted=, service_uuid=, service_name= }` | Listens. Calls `accepted(fd, address)`. |
| `bt:gatt_service { uuid=, characteristics = { { uuid=, read=, write=, notify=, subscribed= }, ... } }` | Offers a GATT service. |
| `bt:pairing_window { seconds=, allow=, paired= }` | Lets other devices pair with this machine. |
| `bt:connect { address=, done=, transport=, number=, encrypted=, pair= }` | Opens a channel. Calls `done(fd)`, or `done(nil, why, errno)`. |
| `bt:forget(address)` | Removes a pairing. |

The first six return an item: `item:remove()`, `item:state()`, `item:number()` for a listener's PSM or channel, and `item:notify(n, data)` for the n-th characteristic of a GATT service, counted from 1.

A UUID is a number such as `0x180f`, or hex digits in a string.

## Channels

Lua has no sockets, so a channel is its file descriptor, with three functions for it:

- `btshare.read(fd, seconds)` returns what has come, `""` when the other side has closed, or `nil` when nothing came in that time.
- `btshare.write(fd, data)` sends.
- `btshare.close(fd)` closes.

## Running

The library starts no threads. Your functions are called from `bt:dispatch()`. `bt:run(seconds)` dispatches for a while, and `bt:run(seconds, until)` stops early when the function `until` returns true. In a loop of your own, `bt:fd()` is the descriptor to wait on.

## Errors

A call that fails returns `nil`, the library's words for it, and the errno, so `assert` works. A mistake in the arguments is a Lua error.

## In an interpreter of your own

On a small system the module can be part of the interpreter: compile `lbtshare.c` and the library's `src/*.c` with it, and register `luaopen_btshare` under the name `btshare`.

## Tests

`make check-lua`, from the top of the repository, runs the tests that need no Bluetooth. `examples/demo.lua` uses every part of the module against a real adapter.
