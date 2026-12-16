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
| `bt:gatt_connect { address=, done=, random=, encrypted=, pair=, notified=, disconnected= }` | Connects to a device's GATT server. Calls `done(client)`, or `done(nil, why, errno)`. |
| `bt:forget(address)` | Removes a pairing. |

The first six return an item: `item:remove()`, `item:state()`, `item:number()` for a listener's PSM or channel, and `item:notify(n, data)` for the n-th characteristic of a GATT service, counted from 1.

A UUID is a number such as `0x180f`, or hex digits in a string.

## Channels

Lua has no sockets, so a channel is its file descriptor, with three functions for it:

- `btshare.read(fd, seconds)` returns what has come, `""` when the other side has closed, or `nil` when nothing came in that time.
- `btshare.write(fd, data)` sends.
- `bt:disconnect(fd)` closes, and ends the link to the device when no program uses it any more.
- `btshare.close(fd)` only closes. It is for a channel whose adapter has been left. For any other channel the library would keep its record of it until the adapter is left, and the link to the device with it.

## The GATT client

`bt:gatt_connect` connects to another device's GATT server and reads what it has. The call returns at once, and the result comes later, from `bt:dispatch()`: your function `done` is called with a client, or with `nil`, the reason and the errno. The kernel lets one program at a time be the GATT client of a device, so a second one is refused.

```lua
bt:gatt_connect { address = "AA:BB:CC:DD:EE:FF", done = function(client, why)
  if not client then
    print("no connection: " .. why)
    return
  end
  for _, c in ipairs(client:characteristics()) do
    if c.properties.read then
      client:read(c.handle, function(data, status) print(c.uuid, data, status) end)
    end
    if c.properties.notify then
      client:subscribe(c.handle)
    end
  end
end, notified = function(handle, data)
  print(handle, #data)
end, disconnected = function()
  print("the device has gone")
end }
bt:run(10)
```

The options `random`, `encrypted` and `pair` mean the same as for `bt:connect`. The function `notified(handle, data)` is called for each notification or indication, and `disconnected()` is called once when the device ends the connection.

A client has these calls:

- `client:characteristics()` returns a list of tables with `handle`, `uuid`, `service_uuid`, `service_handle` and `properties`. The properties are a table in which `read`, `write`, `write_without_response`, `notify` and `indicate` are true when the device says so.
- `client:descriptors()` returns a list of tables with `handle`, `characteristic_handle` and `uuid`.
- `client:mtu()` returns the size of a packet on this connection. A write without an answer holds three bytes less than that.
- `client:read(handle, fn)` reads a characteristic or a descriptor, and calls `fn(data, status)`.
- `client:write(handle, data, with_answer, fn)` writes one, and calls `fn(status)`. Leave `with_answer` out, or give `true`, to have the device confirm the write. With `false` the data is sent and not confirmed, and `fn` hears only that it was sent.
- `client:subscribe(handle, on, fn)` asks for a characteristic's notifications, or stops them when `on` is `false`, and calls `fn(status)`.
- `client:connected()` tells whether the connection is still there.
- `client:close()` ends the connection.

A handle is a number, as the lists give it. The function `fn` may be left out of `write` and `subscribe`. A status of 0 means that it went well. A positive status is the device's own error code, such as 5 when the device wants the link to be authenticated. A status of -1 means that the connection went away before the answer came. For a read, `data` is `nil` when the status is not 0.

UUIDs in these lists are written in full, in lower case, such as `0000180f-0000-1000-8000-00805f9b34fb`.

After the connection has gone, or after `client:close()`, the lists and the packet size can still be asked for. `read`, `write` and `subscribe` then return `nil`, the reason and the errno, as any call that fails does. `disconnected` is not called for a connection that you closed yourself, or that ended because you left the adapter. An answer that was still waited for at that moment comes with status -1.

## Running

The library starts no threads. Your functions are called from `bt:dispatch()`. `bt:run(seconds)` dispatches for a while, and `bt:run(seconds, until)` stops early when the function `until` returns true. In a loop of your own, `bt:fd()` is the descriptor to wait on.

## Errors

A call that fails returns `nil`, the library's words for it, and the errno, so `assert` works. A mistake in the arguments is a Lua error.

## In an interpreter of your own

On a small system the module can be part of the interpreter: compile `lbtshare.c` and the library's `src/*.c` with it, and register `luaopen_btshare` under the name `btshare`.

## Tests

`make check-lua`, from the top of the repository, runs the tests that need no Bluetooth. `examples/demo.lua` uses every part of the module against a real adapter, and `lua demo.lua gattc ADAPTER ADDRESS` shows what another device's GATT server has.
