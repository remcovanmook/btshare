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
| `Forget(address)` | Removes a pairing. |

A channel is an `*os.File`. It can be read and written from a goroutine of its own, with deadlines.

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
