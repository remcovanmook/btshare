# btshare for Go

A Go package for [btshare](https://github.com/remcovanmook/btshare): several programs on one Bluetooth adapter on Linux, with no bluetoothd and no D-Bus.

The C library is compiled into the package with cgo, so a Go program needs no library installed. It needs a C compiler at build time.

```go
import btshare "github.com/remcovanmook/btshare/bindings/go"

bt, err := btshare.Join(btshare.Config{Name: "myprogram", Adapter: "hci0"})
if err != nil {
	log.Fatal(err)
}
defer bt.Leave()

bt.Advertise(btshare.Advert{Name: "my-name", Connectable: true})
bt.Scan(btshare.Scan{Active: true, Found: func(d btshare.Device) {
	fmt.Println(d.Address, d.RSSI, d.Name())
}})
bt.Run(10*time.Second, nil)
```

## What there is

| Call | What it does |
|---|---|
| `Join(Config)` | Joins an adapter. `Leave` leaves it. |
| `Advertise(Advert)` | Adds an advertisement. |
| `Scan(Scan)` | Calls `Found` for each device heard. |
| `Listen(Listen)` | Listens on an L2CAP PSM or an RFCOMM channel. Calls `Accepted` with each connection. |
| `GattService(uuid, []Characteristic)` | Offers a GATT service. `item.Notify` sends a new value. |
| `PairingWindow(PairingWindow)` | Lets other devices pair with this machine. |
| `Connect(Target, done)` and `ConnectWait(Target, timeout)` | Open a channel to a device, with a pairing first if asked. |
| `GattConnect(GattTarget, done)` and `GattConnectWait(GattTarget, timeout)` | Connect to a device's GATT server and read what it has. |
| `Forget(address)` | Removes a pairing. |

A channel is an `*os.File`. It can be read and written from a goroutine of its own, with deadlines. `Close` closes it, but the library keeps its record of the channel until `Leave`, and the link to the device stays up for as long: the module has no call yet that ends the record, because an `*os.File` cannot hand its descriptor back.

## The GATT client

`GattConnect` connects to another device's GATT server and finds out what the device has. The result comes from `Dispatch`, to the function that was given: a `*GattClient`, or an error. `GattConnectWait` does the same and runs the adapter until the result is there.

```go
c, err := bt.GattConnectWait(btshare.GattTarget{
	Address:      "C0:11:22:33:44:55",
	Random:       true,
	OnNotify:     func(handle uint, data []byte) { fmt.Printf("%#x: %q\n", handle, data) },
	OnDisconnect: func() { fmt.Println("the device has gone") },
}, 30*time.Second)
if err != nil {
	log.Fatal(err)
}
for _, ch := range c.Characteristics() {
	fmt.Println(ch.Handle, ch.UUID, ch.Properties, ch.ServiceUUID)
	if ch.Properties&btshare.PropRead != 0 {
		c.Read(ch.Handle, func(data []byte, err error) { fmt.Println(data, err) })
	}
	if ch.Properties&btshare.PropNotify != 0 {
		c.Subscribe(ch.Handle, true, nil)
	}
}
bt.Run(10*time.Second, nil)
c.Close()
```

`Characteristics()` gives every characteristic with its handle, its properties, its UUID and the service it is in. `Descriptors()` gives the descriptors, each with the handle of the characteristic it belongs to. `MTU()` is the size of a packet on the connection.

`Read`, `Write` and `Subscribe` take a handle and a function, which may be nil. They return an error when the request could not be made. When it could, the function is called later, from `Dispatch`, with how it went: nil, an `ATTError` with the device's error code when the device refused, or an `*btshare.Error` when the connection went before the answer came. A write with `withAnswer` set to false is sent and not confirmed, and it has to fit in one packet.

Notifications and indications go to `OnNotify`. `OnDisconnect` is called when the connection goes; it is not called after `Close` or `Leave`. A client that was closed, or whose connection has gone, returns an error with `syscall.ENOTCONN` from every call. The kernel lets one program at a time be the GATT client of a device, so a second connection to the same device fails with `EBUSY`.

`demo gattc ADAPTER ADDRESS` in `examples/demo` shows all of this against a real device.

## One goroutine

The library starts no threads, and an `Adapter` is to be used from one goroutine at a time. The functions that a program gives are called from `Dispatch`, and so from `Run`. Keep the adapter in the goroutine that runs it, and send what other goroutines want through a Go channel. In a loop of your own, wait for `Fd()` to be readable and call `Dispatch()`.

## Errors

A failure is an `*btshare.Error` with the library's own words and its errno: `errors.Is(err, syscall.EADDRINUSE)` tells that bluetoothd or another program that does not share has the adapter.

## Cross-compiling

cgo needs a C compiler for the target. With zig, for a static binary:

```bash
CGO_ENABLED=1 GOOS=linux GOARCH=arm64 CC="zig cc -target aarch64-linux-musl" go build -ldflags "-linkmode external -extldflags -static" ./examples/demo
```

## Tests

`make check-go`, from the top of the repository, runs `go vet` and the tests that need no Bluetooth. `examples/demo` uses every part of the package against a real adapter.
