// SPDX-License-Identifier: BSD-2-Clause

// Package btshare lets several programs use one Bluetooth adapter on Linux, with no bluetoothd
// and no D-Bus. It is the C library of the same name, compiled into the package with cgo.
//
//	bt, err := btshare.Join(btshare.Config{Name: "myprogram", Adapter: "hci0"})
//	if err != nil { ... }
//	defer bt.Leave()
//	bt.Advertise(btshare.Advert{Name: "my-name", Connectable: true})
//	bt.Scan(btshare.Scan{Active: true, Found: func(d btshare.Device) { fmt.Println(d.Address, d.Name()) }})
//	bt.Run(10*time.Second, nil)
//
// The library starts no threads. The functions that a program gives are called from Dispatch,
// and so from Run. An Adapter is to be used from one goroutine at a time: keep it in the
// goroutine that runs it, and send what other goroutines want through a channel.
//
// docs/DESIGN.md in the repository says what the library does and why.
package btshare

/*
#cgo CFLAGS: -std=gnu11 -I${SRCDIR}/../../include
#include <stdlib.h>
#include "glue.h"
*/
import "C"

import (
	"encoding/hex"
	"errors"
	"fmt"
	"os"
	"runtime"
	"runtime/cgo"
	"strings"
	"syscall"
	"time"
	"unsafe"
)

// Error is a failure of the library: the errno, and the library's own words for it.
type Error struct {
	Errno syscall.Errno
	Why   string
}

func (e *Error) Error() string { return e.Why }

// Unwrap gives the errno, so that errors.Is(err, syscall.EADDRINUSE) works.
func (e *Error) Unwrap() error { return e.Errno }

// The library's errno and words are the calling thread's: every call that may fail runs with the
// goroutine held on its thread until they have been read.
func failure() error {
	return &Error{syscall.Errno(C.go_errno()), C.GoString(C.bts_why())}
}

// Transport is what a channel goes over.
type Transport int

const (
	L2CAP  Transport = 1 // an L2CAP channel over LE, by its PSM
	RFCOMM Transport = 2 // an RFCOMM channel over classic Bluetooth
	GATT   Transport = 3 // the GATT channel of an LE link: for Connect only
)

// UUID is 2 or 16 bytes, as the UUID is written. See UUID16 and ParseUUID.
type UUID []byte

// UUID16 is a 16-bit UUID, such as 0x180f.
func UUID16(v uint16) UUID { return UUID{byte(v >> 8), byte(v)} }

// ParseUUID reads "ff10" or "6e400001-b5a3-f393-e0a9-e50e24dcca9e".
func ParseUUID(s string) (UUID, error) {
	b, err := hex.DecodeString(strings.ReplaceAll(s, "-", ""))
	if err != nil || (len(b) != 2 && len(b) != 16) {
		return nil, errors.New("a UUID is 4 or 32 hex digits")
	}
	return b, nil
}

// String is the UUID as it is written: "180f", or "6e400001-b5a3-f393-e0a9-e50e24dcca9e".
func (u UUID) String() string {
	h := hex.EncodeToString(u)
	if len(u) != 16 {
		return h
	}
	return h[:8] + "-" + h[8:12] + "-" + h[12:16] + "-" + h[16:20] + "-" + h[20:]
}

func (u UUID) reversed() []byte {
	r := make([]byte, len(u))
	for i := range u {
		r[i] = u[len(u)-1-i]
	}
	return r
}

// Config says which adapter to join, and under what name.
type Config struct {
	Name      string             // this program, unique on the machine
	Adapter   string             // "hci0", an address, or "" for the first
	OnAdapter func(state string) // "gone", "back", "off", "on"
	RunDir    string             // "" for /run/btshare
	KeyDir    string             // "" for /var/lib/btshare
}

// Adapter is an adapter that this program has joined.
type Adapter struct {
	b         *C.struct_bts
	h         cgo.Handle
	onAdapter func(string)
	items     map[*Item]struct{}
	pending   map[cgo.Handle]struct{}
	clients   map[*GattClient]struct{}
}

// Item is something that was added: an advertisement, a scan, a listener, a pairing window, a GATT service.
type Item struct {
	a       *Adapter
	it      *C.struct_bts_item
	h       cgo.Handle
	OnState func(state string) // "pending", "up", "down"

	transport Transport
	found     func(Device)
	accepted  func(*os.File, string)
	allow     func(string) bool
	paired    func(string, bool)
	chrcs     []Characteristic
}

// Join joins an adapter. The error is an *Error; with errno EADDRINUSE when bluetoothd or another
// program that does not share has the adapter.
func Join(c Config) (*Adapter, error) {
	a := &Adapter{onAdapter: c.OnAdapter, items: map[*Item]struct{}{}, pending: map[cgo.Handle]struct{}{}, clients: map[*GattClient]struct{}{}}
	a.h = cgo.NewHandle(a)
	name := C.CString(c.Name)
	defer C.free(unsafe.Pointer(name))
	adapter, runDir, keyDir := optional(c.Adapter), optional(c.RunDir), optional(c.KeyDir)
	defer C.free(unsafe.Pointer(adapter))
	defer C.free(unsafe.Pointer(runDir))
	defer C.free(unsafe.Pointer(keyDir))
	runtime.LockOSThread()
	defer runtime.UnlockOSThread()
	a.b = C.go_join(name, adapter, runDir, keyDir, C.uintptr_t(a.h))
	if a.b == nil {
		err := failure()
		a.h.Delete()
		return nil, err
	}
	return a, nil
}

func optional(s string) *C.char {
	if s == "" {
		return nil
	}
	return C.CString(s)
}

// Leave removes what the program added and leaves the adapter.
func (a *Adapter) Leave() {
	if a.b == nil {
		return
	}
	C.bts_leave(a.b) // the GATT clients' open requests are answered from here: the connection has gone
	a.b = nil
	for c := range a.clients {
		c.g = nil
		c.h.Delete()
	}
	a.clients = nil
	for it := range a.items {
		it.it = nil
		it.h.Delete()
	}
	for h := range a.pending {
		h.Delete()
	}
	a.items, a.pending = nil, nil
	a.h.Delete()
}

// Address is the adapter's address.
func (a *Adapter) Address() string { return C.GoString(C.bts_adapter(a.b)) }

// Index is N in hciN now; -1 while the adapter is gone.
func (a *Adapter) Index() int { return int(C.bts_index(a.b)) }

// Keys is how many devices had keys at the last load.
func (a *Adapter) Keys() int { return int(C.bts_keys(a.b)) }

// Fd is a file descriptor that is readable when the library has something to do.
func (a *Adapter) Fd() int { return int(C.bts_fd(a.b)) }

// Dispatch lets the library work, and calls the program's functions.
func (a *Adapter) Dispatch() error {
	if a.b == nil {
		return nil
	}
	runtime.LockOSThread()
	defer runtime.UnlockOSThread()
	if C.bts_dispatch(a.b) < 0 {
		return &Error{syscall.EIO, "the kernel's Bluetooth management socket has failed"}
	}
	return nil
}

// Run dispatches for a time (0: for ever), or until the function says so.
func (a *Adapter) Run(d time.Duration, until func() bool) error {
	var end time.Time
	if d > 0 {
		end = time.Now().Add(d)
	}
	for a.b != nil && !(until != nil && until()) {
		wait := 200 * time.Millisecond
		if d > 0 {
			left := time.Until(end)
			if left <= 0 {
				break
			}
			if left < wait || until == nil {
				wait = left
			}
		} else if until == nil {
			wait = -1
		}
		ms := -1
		if wait >= 0 {
			ms = int(wait / time.Millisecond)
		}
		n := C.go_wait(C.bts_fd(a.b), C.int(ms))
		if n > 0 {
			if err := a.Dispatch(); err != nil {
				return err
			}
		}
	}
	return nil
}

func (a *Adapter) add(it *Item, make func(h C.uintptr_t) *C.struct_bts_item) (*Item, error) {
	it.a = a
	it.h = cgo.NewHandle(it)
	runtime.LockOSThread()
	defer runtime.UnlockOSThread()
	it.it = make(C.uintptr_t(it.h))
	if it.it == nil {
		err := failure()
		it.h.Delete()
		return nil, err
	}
	a.items[it] = struct{}{}
	return it, nil
}

// Advert is an advertisement: Data as it goes on air, or a Name.
type Advert struct {
	Data, ScanResponse []byte
	Name               string
	Connectable        bool
	MinMs, MaxMs       uint // the interval; 0 for the kernel's
	OnState            func(string)
}

// Advertise adds an advertisement. The library keeps it on air.
func (a *Adapter) Advertise(ad Advert) (*Item, error) {
	data := ad.Data
	if data == nil {
		n := ad.Name
		if len(n) > 26 {
			n = n[:26]
		}
		data = append([]byte{byte(len(n) + 1), 0x09}, n...)
	}
	d, r := C.CBytes(data), C.CBytes(ad.ScanResponse)
	defer C.free(d)
	defer C.free(r)
	max := ad.MaxMs
	if max == 0 {
		max = ad.MinMs
	}
	return a.add(&Item{OnState: ad.OnState}, func(h C.uintptr_t) *C.struct_bts_item {
		return C.go_advertise(a.b, d, C.uint(len(data)), r, C.uint(len(ad.ScanResponse)), cbool(ad.Connectable),
			cbool(ad.Connectable), C.uint(ad.MinMs), C.uint(max), h)
	})
}

func cbool(b bool) C.int {
	if b {
		return 1
	}
	return 0
}

// Device is a device that a scan heard. Data is its advertisement as it was on air.
type Device struct {
	Address     string
	Random      bool
	RSSI        int
	Connectable bool
	Data        []byte
}

// Name is the device's name, if its advertisement has one.
func (d Device) Name() string {
	for i := 0; i+1 < len(d.Data) && d.Data[i] != 0; i += int(d.Data[i]) + 1 {
		if (d.Data[i+1] == 0x08 || d.Data[i+1] == 0x09) && i+1+int(d.Data[i]) <= len(d.Data) {
			return string(d.Data[i+2 : i+1+int(d.Data[i])])
		}
	}
	return ""
}

// Scan says what to scan for. Service filters on a service's UUID; or give ADType and Value.
type Scan struct {
	Active   bool // ask each device, which also gets its name
	Service  UUID
	ADType   byte
	Value    []byte
	RepeatMs uint
	Found    func(Device)
	OnState  func(string)
}

// Scan adds a scan: Found is called for each device heard.
func (a *Adapter) Scan(s Scan) (*Item, error) {
	if s.Found == nil {
		return nil, errors.New("a scan needs a Found function")
	}
	adType, value := s.ADType, s.Value
	if s.Service != nil { // on air the UUID's last byte comes first
		value = s.Service.reversed()
		adType = 0x03
		if len(value) == 16 {
			adType = 0x07
		}
	}
	v := C.CBytes(value)
	defer C.free(v)
	return a.add(&Item{OnState: s.OnState, found: s.Found}, func(h C.uintptr_t) *C.struct_bts_item {
		return C.go_scan(a.b, cbool(s.Active), C.uint(adType), v, C.uint(len(value)), C.uint(s.RepeatMs), h)
	})
}

// Listen says what to listen on. With ServiceUUID an RFCOMM listener is a service that devices can find.
type Listen struct {
	Transport   Transport
	Number      uint // the PSM or channel; 0 for a free one
	Encrypted   bool
	ServiceUUID UUID
	ServiceName string
	Accepted    func(channel *os.File, peer string)
	OnState     func(string)
}

// Listen adds a listener. Each connection is given to Accepted as a file, which is the program's to close.
func (a *Adapter) Listen(l Listen) (*Item, error) {
	if l.Accepted == nil {
		return nil, errors.New("a listener needs an Accepted function")
	}
	if l.Transport == 0 {
		l.Transport = L2CAP
	}
	var u unsafe.Pointer
	if l.ServiceUUID != nil {
		u = C.CBytes(l.ServiceUUID)
		defer C.free(u)
	}
	name := optional(l.ServiceName)
	defer C.free(unsafe.Pointer(name))
	sec := C.int(0)
	if l.Encrypted {
		sec = 1
	}
	return a.add(&Item{OnState: l.OnState, accepted: l.Accepted, transport: l.Transport}, func(h C.uintptr_t) *C.struct_bts_item {
		return C.go_listen(a.b, C.int(l.Transport), C.uint(l.Number), sec, u, C.uint(len(l.ServiceUUID)), name, h)
	})
}

// PairingWindow lets other devices pair with this machine, for Seconds (0: until it is removed).
type PairingWindow struct {
	Seconds uint
	Allow   func(peer string) bool // nil: every device
	Paired  func(peer string, ok bool)
	OnState func(string)
}

// PairingWindow opens a pairing window. Only one program at a time can have one.
func (a *Adapter) PairingWindow(p PairingWindow) (*Item, error) {
	return a.add(&Item{OnState: p.OnState, allow: p.Allow, paired: p.Paired}, func(h C.uintptr_t) *C.struct_bts_item {
		return C.go_pairing(a.b, C.uint(p.Seconds), cbool(p.Allow != nil), h)
	})
}

// Characteristic is one characteristic of a GATT service. A Read or Write that returns an error refuses the request.
type Characteristic struct {
	UUID       UUID
	Read       func(peer string) ([]byte, error)
	Write      func(peer string, data []byte) error
	Notify     bool
	Subscribed func(peer string, on bool)
	Encrypted  bool
}

// GattService offers a GATT service. Notify takes an index into the characteristics.
func (a *Adapter) GattService(uuid UUID, chrcs []Characteristic) (*Item, error) {
	if len(chrcs) > 8 {
		return nil, errors.New("a GATT service has at most 8 characteristics")
	}
	su := C.CBytes(uuid)
	defer C.free(su)
	array := (*C.struct_bts_chrc)(C.calloc(C.size_t(len(chrcs)+1), C.size_t(unsafe.Sizeof(C.struct_bts_chrc{}))))
	defer C.free(unsafe.Pointer(array))
	cs := unsafe.Slice(array, len(chrcs))
	for i, c := range chrcs {
		cu := C.CBytes(c.UUID)
		defer C.free(cu)
		props := 0
		if c.Read != nil {
			props |= 0x02
		}
		if c.Write != nil {
			props |= 0x08
		}
		if c.Notify {
			props |= 0x10
		}
		cs[i].uuid = (*C.uchar)(cu)
		cs[i].uuid_len = C.uint(len(c.UUID))
		cs[i].properties = C.uint(props)
		cs[i].encrypted = cbool(c.Encrypted)
	}
	return a.add(&Item{chrcs: chrcs}, func(h C.uintptr_t) *C.struct_bts_item {
		return C.go_gatt(a.b, su, C.uint(len(uuid)), array, C.uint(len(chrcs)), h)
	})
}

// Notify sends a new value of a GATT service's characteristic to the devices that subscribed.
func (it *Item) Notify(characteristic int, data []byte) error {
	d := C.CBytes(data)
	defer C.free(d)
	runtime.LockOSThread()
	defer runtime.UnlockOSThread()
	if it.it == nil || C.bts_notify(it.it, C.uint(characteristic), d, C.uint(len(data))) < 0 {
		return failure()
	}
	return nil
}

// State is "pending", "up", "down", or "removed".
func (it *Item) State() string {
	if it.it == nil {
		return "removed"
	}
	return [...]string{"pending", "up", "down"}[C.bts_state(it.it)]
}

// Number is a listener's PSM or RFCOMM channel.
func (it *Item) Number() uint {
	if it.it == nil {
		return 0
	}
	return uint(C.bts_number(it.it))
}

// Remove takes the item away.
func (it *Item) Remove() {
	if it.it == nil {
		return
	}
	C.bts_remove(it.it)
	it.it = nil
	delete(it.a.items, it)
	it.h.Delete()
}

// Target is a channel to open.
type Target struct {
	Address   string
	Random    bool // an LE random address: a scan says so
	Transport Transport
	Number    uint
	Encrypted bool
	Pair      bool // pair first, if the devices are not paired
}

type pendingConnect struct {
	a    *Adapter
	t    Transport
	done func(*os.File, error)
}

// Connect starts opening a channel. Done is called from Dispatch with the channel, or with an *Error.
func (a *Adapter) Connect(t Target, done func(channel *os.File, err error)) error {
	if t.Transport == 0 {
		t.Transport = L2CAP
	}
	h := cgo.NewHandle(&pendingConnect{a, t.Transport, done})
	address := C.CString(t.Address)
	defer C.free(unsafe.Pointer(address))
	sec := C.int(0)
	if t.Encrypted {
		sec = 1
	}
	runtime.LockOSThread()
	defer runtime.UnlockOSThread()
	if C.go_connect(a.b, address, cbool(t.Random), C.int(t.Transport), C.uint(t.Number), sec, cbool(t.Pair), C.uintptr_t(h)) < 0 {
		err := failure()
		h.Delete()
		return err
	}
	a.pending[h] = struct{}{}
	return nil
}

// ConnectWait is Connect, and Run until the channel is open or the attempt has failed.
func (a *Adapter) ConnectWait(t Target, timeout time.Duration) (*os.File, error) {
	var channel *os.File
	var failed error
	over := false
	if err := a.Connect(t, func(c *os.File, err error) { channel, failed, over = c, err, true }); err != nil {
		return nil, err
	}
	if err := a.Run(timeout, func() bool { return over }); err != nil {
		return nil, err
	}
	if !over {
		return nil, &Error{syscall.ETIMEDOUT, fmt.Sprintf("no answer from %s", t.Address)}
	}
	return channel, failed
}

// Forget removes the pairing with a device.
func (a *Adapter) Forget(address string) error {
	s := C.CString(address)
	defer C.free(unsafe.Pointer(s))
	runtime.LockOSThread()
	defer runtime.UnlockOSThread()
	if C.bts_forget(a.b, s) < 0 {
		return failure()
	}
	return nil
}

// Properties is what a characteristic of another device can do, as the device says.
type Properties uint

const (
	PropRead          Properties = 0x02
	PropWriteNoAnswer Properties = 0x04
	PropWrite         Properties = 0x08
	PropNotify        Properties = 0x10
	PropIndicate      Properties = 0x20
)

func (p Properties) String() string {
	var names []string
	for _, n := range []struct {
		bit  Properties
		name string
	}{{PropRead, "read"}, {PropWriteNoAnswer, "write-without-response"}, {PropWrite, "write"}, {PropNotify, "notify"}, {PropIndicate, "indicate"}} {
		if p&n.bit != 0 {
			names = append(names, n.name)
		}
	}
	return strings.Join(names, ",")
}

// RemoteCharacteristic is a characteristic of another device, as its GATT server describes it.
type RemoteCharacteristic struct {
	Handle        uint // of its value: what Read, Write and Subscribe take
	Properties    Properties
	UUID          UUID
	ServiceUUID   UUID // the service it is in
	ServiceHandle uint
}

// Descriptor says more about a characteristic of another device. It is read and written by its
// handle, as a characteristic's value is.
type Descriptor struct {
	Handle         uint
	Characteristic uint // the handle of the characteristic it belongs to
	UUID           UUID
}

// ATTError is a device's refusal of a read, a write or a subscription: its error code, such as
// 0x05 for "insufficient authentication".
type ATTError byte

func (e ATTError) Error() string {
	names := map[ATTError]string{0x01: "invalid handle", 0x02: "read not permitted", 0x03: "write not permitted",
		0x05: "insufficient authentication", 0x06: "request not supported", 0x08: "insufficient authorization",
		0x0a: "attribute not found", 0x0d: "invalid attribute value length", 0x0f: "insufficient encryption"}
	if n, ok := names[e]; ok {
		return fmt.Sprintf("the device refused the request: %s (ATT error %#02x)", n, byte(e))
	}
	return fmt.Sprintf("the device refused the request: ATT error %#02x", byte(e))
}

// GattTarget is a device whose GATT server to connect to.
type GattTarget struct {
	Address      string
	Random       bool // an LE random address: a scan says so
	Encrypted    bool
	Pair         bool // pair first, if the devices are not paired
	OnNotify     func(handle uint, data []byte)
	OnDisconnect func()
}

// GattClient is a connection to another device's GATT server. GattConnect makes one.
//
// Read, Write and Subscribe take a characteristic's handle, and a function (or nil) that hears
// from Dispatch how it went: nil, an ATTError when the device refused, or an *Error when the
// connection has gone. OnNotify and OnDisconnect may be set at any time. After Close, and after
// OnDisconnect, every call returns an *Error with ENOTCONN.
type GattClient struct {
	Address      string
	OnNotify     func(handle uint, data []byte) // a notification or an indication of a characteristic
	OnDisconnect func()                         // the connection has gone; not called after Close or Leave

	a     *Adapter
	g     *C.struct_bts_gattc // nil when the library's client is not there (any more)
	h     cgo.Handle
	done  func(*GattClient, error)
	chrcs []RemoteCharacteristic
	descs []Descriptor
	mtu   uint
}

type gattRequest struct {
	c    *GattClient
	read func([]byte, error)
	done func(error)
}

// GattConnect starts a connection to a device's GATT server, and reads what the device has. Done is
// called from Dispatch with the client, or with an *Error. The kernel lets one program at a time
// be the GATT client of a device: a second one gets EBUSY.
func (a *Adapter) GattConnect(t GattTarget, done func(client *GattClient, err error)) error {
	if done == nil {
		return errors.New("a GATT connection needs a function for the result")
	}
	if a.b == nil {
		return &Error{syscall.ENOTCONN, "the adapter has been left"}
	}
	c := &GattClient{Address: t.Address, OnNotify: t.OnNotify, OnDisconnect: t.OnDisconnect, a: a, done: done, mtu: 23}
	c.h = cgo.NewHandle(c)
	address := C.CString(t.Address)
	defer C.free(unsafe.Pointer(address))
	a.clients[c] = struct{}{} // alive until it has ended, whatever the program keeps
	runtime.LockOSThread()
	defer runtime.UnlockOSThread()
	if C.go_gatt_connect(a.b, address, cbool(t.Random), cbool(t.Encrypted), cbool(t.Pair), C.uintptr_t(c.h)) < 0 {
		err := failure()
		c.over()
		return err
	}
	return nil
}

// GattConnectWait is GattConnect, and Run until the device's table has been read or the attempt has failed.
func (a *Adapter) GattConnectWait(t GattTarget, timeout time.Duration) (*GattClient, error) {
	var client *GattClient
	var failed error
	over := false
	if err := a.GattConnect(t, func(c *GattClient, err error) { client, failed, over = c, err, true }); err != nil {
		return nil, err
	}
	if err := a.Run(timeout, func() bool { return over }); err != nil {
		return nil, err
	}
	if !over {
		return nil, &Error{syscall.ETIMEDOUT, fmt.Sprintf("no answer from %s", t.Address)}
	}
	return client, failed
}

// The library's client is not there any more, or is not to be used any more: nothing of it is kept.
func (c *GattClient) over() {
	if c.h == 0 {
		return
	}
	c.g = nil
	if c.a != nil && c.a.clients != nil {
		delete(c.a.clients, c)
	}
	c.h.Delete()
	c.h = 0
}

func (c *GattClient) notThere() error {
	return &Error{syscall.ENOTCONN, fmt.Sprintf("the GATT connection to %s is not there", c.Address)}
}

// How a request went, from the library's status: 0, the device's error code, or -1.
func (c *GattClient) status(s int) error {
	if s == 0 {
		return nil
	}
	if s < 0 {
		return &Error{syscall.ENOTCONN, fmt.Sprintf("the GATT connection to %s has gone", c.Address)}
	}
	return ATTError(s)
}

// Connected tells whether the connection is there.
func (c *GattClient) Connected() bool { return c.g != nil }

// Characteristics is what the device has: every characteristic, with the service it is in.
func (c *GattClient) Characteristics() []RemoteCharacteristic { return c.chrcs }

// Descriptors is the descriptors that the device's characteristics have.
func (c *GattClient) Descriptors() []Descriptor { return c.descs }

// MTU is the size of a packet on this connection. A write without an answer holds at most MTU-3 bytes.
func (c *GattClient) MTU() uint { return c.mtu }

// One request to the library. On a failure the function is not called, and nothing is kept.
func (c *GattClient) request(r *gattRequest, ask func(h C.uintptr_t) C.int) error {
	if c.g == nil {
		return c.notThere()
	}
	r.c = c
	h := cgo.NewHandle(r)
	runtime.LockOSThread()
	defer runtime.UnlockOSThread()
	if ask(C.uintptr_t(h)) < 0 {
		err := failure()
		h.Delete()
		return err
	}
	return nil
}

// Read asks for a characteristic's or a descriptor's value, up to 512 bytes. Done is called from Dispatch.
func (c *GattClient) Read(handle uint, done func(data []byte, err error)) error {
	return c.request(&gattRequest{read: done}, func(h C.uintptr_t) C.int {
		return C.go_gattc_read(c.g, C.uint(handle), h)
	})
}

// Write sends a value, of at most 512 bytes. With withAnswer the device confirms it, and done
// hears that. Without, it is sent and not confirmed, it has to fit in a packet, and done hears
// that it was sent.
func (c *GattClient) Write(handle uint, data []byte, withAnswer bool, done func(err error)) error {
	d := C.CBytes(data) // the library takes a copy
	defer C.free(d)
	return c.request(&gattRequest{done: done}, func(h C.uintptr_t) C.int {
		return C.go_gattc_write(c.g, C.uint(handle), d, C.uint(len(data)), cbool(withAnswer), h)
	})
}

// Subscribe asks for a characteristic's notifications (indications, where it has only those), or
// stops them. They go to OnNotify.
func (c *GattClient) Subscribe(handle uint, on bool, done func(err error)) error {
	return c.request(&gattRequest{done: done}, func(h C.uintptr_t) C.int {
		return C.go_gattc_subscribe(c.g, C.uint(handle), cbool(on), h)
	})
}

// Close ends the connection from this side. Requests that have no answer yet are answered from
// the next Dispatch with an *Error. OnDisconnect is not called.
func (c *GattClient) Close() {
	if c.g == nil {
		return
	}
	C.bts_gattc_close(c.g) // the library frees its client in the next Dispatch, and calls nothing of this client but the open requests
	c.over()
}

// The library's client is ready: what it found is copied, as its tables go with it.
func (c *GattClient) ready(g *C.struct_bts_gattc) {
	var ct *C.struct_bts_gattc_chrc
	var dt *C.struct_bts_gattc_desc
	c.g = g
	c.mtu = uint(C.bts_gattc_mtu(g))
	c.chrcs, c.descs = nil, nil
	if n := int(C.go_gattc_table(g, &ct)); n > 0 {
		for _, e := range unsafe.Slice(ct, n) {
			c.chrcs = append(c.chrcs, RemoteCharacteristic{uint(e.handle), Properties(e.properties), cuuid(&e.uuid, e.uuid_len),
				cuuid(&e.service, e.service_len), uint(e.service_handle)})
		}
	}
	if n := int(C.go_gattc_descriptors(g, &dt)); n > 0 {
		for _, e := range unsafe.Slice(dt, n) {
			c.descs = append(c.descs, Descriptor{uint(e.handle), uint(e.characteristic), cuuid(&e.uuid, e.uuid_len)})
		}
	}
}

func cuuid(u *[16]C.uchar, n C.uint) UUID {
	if n > 16 {
		n = 16
	}
	return UUID(C.GoBytes(unsafe.Pointer(u), C.int(n)))
}

// The result of GattConnect: with no client the library has freed its own, or never had one.
func (c *GattClient) connected(g *C.struct_bts_gattc, err error) {
	done := c.done
	c.done = nil
	if g == nil {
		c.over()
		done(nil, err)
		return
	}
	c.ready(g)
	done(c, nil)
}

// The library frees its client when this returns.
func (c *GattClient) disconnected() {
	c.over()
	if c.OnDisconnect != nil {
		c.OnDisconnect()
	}
}

// The answer to one request: it is the last that is heard of it.
func gattAnswered(h cgo.Handle, status int, data []byte) {
	r := h.Value().(*gattRequest)
	h.Delete()
	err := r.c.status(status)
	if err != nil {
		data = nil
	}
	if r.read != nil {
		r.read(data, err)
	} else if r.done != nil {
		r.done(err)
	}
}

func channel(fd C.int, peer string) *os.File {
	syscall.SetNonblock(int(fd), true) // so that the file's deadlines work
	return os.NewFile(uintptr(fd), "bluetooth:"+peer)
}

// ---- what the library calls, through glue.c ----

//export goAdapter
func goAdapter(h C.uintptr_t, state C.int) {
	a := cgo.Handle(h).Value().(*Adapter)
	if a.onAdapter != nil {
		a.onAdapter([...]string{"gone", "back", "off", "on"}[state])
	}
}

//export goNotice
func goNotice(h C.uintptr_t, state C.int) {
	it := cgo.Handle(h).Value().(*Item)
	if it.OnState != nil {
		it.OnState([...]string{"pending", "up", "down"}[state])
	}
}

//export goFound
func goFound(h C.uintptr_t, d *C.struct_bts_found) {
	it := cgo.Handle(h).Value().(*Item)
	it.found(Device{C.GoString(d.address), d.random != 0, int(d.rssi), d.connectable != 0,
		C.GoBytes(unsafe.Pointer(d.data), C.int(d.data_len))})
}

//export goAccepted
func goAccepted(h C.uintptr_t, fd C.int, peer *C.char) {
	it := cgo.Handle(h).Value().(*Item)
	p := C.GoString(peer)
	it.accepted(channel(fd, p), p)
}

//export goAllow
func goAllow(h C.uintptr_t, peer *C.char) C.int {
	return cbool(cgo.Handle(h).Value().(*Item).allow(C.GoString(peer)))
}

//export goPaired
func goPaired(h C.uintptr_t, peer *C.char, ok C.int) {
	it := cgo.Handle(h).Value().(*Item)
	if it.paired != nil {
		it.paired(C.GoString(peer), ok != 0)
	}
}

//export goRead
func goRead(h C.uintptr_t, chrc C.uint, peer *C.char, out *C.uchar) C.int {
	it := cgo.Handle(h).Value().(*Item)
	if int(chrc) >= len(it.chrcs) || it.chrcs[chrc].Read == nil {
		return -1
	}
	v, err := it.chrcs[chrc].Read(C.GoString(peer))
	if err != nil || len(v) > 512 {
		return -1
	}
	copy(unsafe.Slice((*byte)(unsafe.Pointer(out)), 512), v)
	return C.int(len(v))
}

//export goWrite
func goWrite(h C.uintptr_t, chrc C.uint, peer *C.char, data *C.uchar, n C.uint) C.int {
	it := cgo.Handle(h).Value().(*Item)
	if int(chrc) >= len(it.chrcs) || it.chrcs[chrc].Write == nil {
		return -1
	}
	if it.chrcs[chrc].Write(C.GoString(peer), C.GoBytes(unsafe.Pointer(data), C.int(n))) != nil {
		return -1
	}
	return 0
}

//export goSubscribed
func goSubscribed(h C.uintptr_t, chrc C.uint, peer *C.char, on C.int) {
	it := cgo.Handle(h).Value().(*Item)
	if int(chrc) < len(it.chrcs) && it.chrcs[chrc].Subscribed != nil {
		it.chrcs[chrc].Subscribed(C.GoString(peer), on != 0)
	}
}

//export goDone
func goDone(h C.uintptr_t, fd C.int, code C.int, why *C.char) {
	p := cgo.Handle(h).Value().(*pendingConnect)
	delete(p.a.pending, cgo.Handle(h))
	cgo.Handle(h).Delete()
	if fd < 0 {
		p.done(nil, &Error{syscall.Errno(code), C.GoString(why)})
		return
	}
	p.done(channel(fd, ""), nil)
}

//export goGattConnected
func goGattConnected(h C.uintptr_t, g *C.struct_bts_gattc, code C.int, why *C.char) {
	c := cgo.Handle(h).Value().(*GattClient)
	if g == nil {
		c.connected(nil, &Error{syscall.Errno(code), C.GoString(why)})
		return
	}
	c.connected(g, nil)
}

//export goGattDisconnected
func goGattDisconnected(h C.uintptr_t) {
	cgo.Handle(h).Value().(*GattClient).disconnected()
}

//export goGattNotified
func goGattNotified(h C.uintptr_t, handle C.uint, data *C.uchar, n C.uint) {
	c := cgo.Handle(h).Value().(*GattClient)
	if c.OnNotify != nil {
		c.OnNotify(uint(handle), C.GoBytes(unsafe.Pointer(data), C.int(n)))
	}
}

//export goGattRead
func goGattRead(h C.uintptr_t, status C.int, data *C.uchar, n C.uint) {
	gattAnswered(cgo.Handle(h), int(status), C.GoBytes(unsafe.Pointer(data), C.int(n)))
}

//export goGattDone
func goGattDone(h C.uintptr_t, status C.int) {
	gattAnswered(cgo.Handle(h), int(status), nil)
}
