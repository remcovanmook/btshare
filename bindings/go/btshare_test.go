// SPDX-License-Identifier: BSD-2-Clause
package btshare

import (
	"errors"
	"runtime/cgo"
	"syscall"
	"testing"
)

// Tests that need no Bluetooth: calls that cannot work say why.

func TestBadNameIsRefused(t *testing.T) {
	_, err := Join(Config{Name: "not a name"})
	var e *Error
	if !errors.As(err, &e) || e.Why == "" || !errors.Is(err, syscall.EINVAL) {
		t.Fatalf("got %v", err)
	}
}

func TestAdapterThatIsNotThere(t *testing.T) {
	_, err := Join(Config{Name: "test", Adapter: "hci250"})
	if err == nil || err.Error() == "" {
		t.Fatalf("got %v", err)
	}
}

func TestUUIDs(t *testing.T) {
	if u, err := ParseUUID("6e400001-b5a3-f393-e0a9-e50e24dcca9e"); err != nil || len(u) != 16 || u.reversed()[0] != 0x9e {
		t.Fatalf("got %v %v", u, err)
	}
	if _, err := ParseUUID("abc"); err == nil {
		t.Fatal("abc is no UUID")
	}
	if u := UUID16(0x180f); u[0] != 0x18 || u[1] != 0x0f {
		t.Fatalf("got %v", u)
	}
}

func TestDeviceName(t *testing.T) {
	d := Device{Data: append([]byte{2, 0x01, 0x06, 6, 0x09}, "box-7"...)}
	if d.Name() != "box-7" {
		t.Fatalf("got %q", d.Name())
	}
}

func TestUUIDString(t *testing.T) {
	const long = "6e400001-b5a3-f393-e0a9-e50e24dcca9e"
	if u, _ := ParseUUID(long); u.String() != long {
		t.Fatalf("got %s", u)
	}
	if s := UUID16(0x180f).String(); s != "180f" {
		t.Fatalf("got %s", s)
	}
}

func TestProperties(t *testing.T) {
	if s := (PropRead | PropNotify).String(); s != "read,notify" {
		t.Fatalf("got %q", s)
	}
}

func TestGattConnectNeedsAnAdapter(t *testing.T) {
	a := &Adapter{}
	if err := a.GattConnect(GattTarget{Address: "00:11:22:33:44:55"}, nil); err == nil {
		t.Fatal("no function for the result, and no error")
	}
	err := a.GattConnect(GattTarget{Address: "00:11:22:33:44:55"}, func(*GattClient, error) {})
	if !errors.Is(err, syscall.ENOTCONN) {
		t.Fatalf("got %v", err)
	}
}

// A client whose connection is not there refuses every call, and calls no function.
func TestGattClientThatIsNotThere(t *testing.T) {
	c := &GattClient{Address: "00:11:22:33:44:55", mtu: 23}
	called := false
	for _, err := range []error{
		c.Read(3, func([]byte, error) { called = true }),
		c.Write(3, []byte("x"), true, func(error) { called = true }),
		c.Write(3, nil, false, nil),
		c.Subscribe(3, true, func(error) { called = true }),
	} {
		var e *Error
		if !errors.As(err, &e) || e.Why == "" || !errors.Is(err, syscall.ENOTCONN) {
			t.Fatalf("got %v", err)
		}
	}
	c.Close()
	c.Close()
	if called || c.Connected() || c.MTU() != 23 || len(c.Characteristics()) != 0 || len(c.Descriptors()) != 0 {
		t.Fatal("a client that is not there did something")
	}
}

func deleted(h cgo.Handle) (gone bool) {
	defer func() { gone = recover() != nil }()
	h.Value()
	return false
}

// What the library's answers become, and that a request's handle goes with its answer.
func TestGattAnswers(t *testing.T) {
	c := &GattClient{Address: "00:11:22:33:44:55"}
	var data []byte
	var err error
	n := 0
	read := func(d []byte, e error) { data, err, n = d, e, n+1 }

	h := cgo.NewHandle(&gattRequest{c: c, read: read})
	gattAnswered(h, 0, []byte("value"))
	if string(data) != "value" || err != nil || !deleted(h) {
		t.Fatalf("got %q %v", data, err)
	}
	h = cgo.NewHandle(&gattRequest{c: c, read: read})
	gattAnswered(h, 0x05, []byte("junk"))
	var att ATTError
	if data != nil || !errors.As(err, &att) || att != 0x05 || err.Error() == "" || !deleted(h) {
		t.Fatalf("got %q %v", data, err)
	}
	h = cgo.NewHandle(&gattRequest{c: c, done: func(e error) { err, n = e, n+1 }})
	gattAnswered(h, -1, nil)
	if !errors.Is(err, syscall.ENOTCONN) || !deleted(h) {
		t.Fatalf("got %v", err)
	}
	h = cgo.NewHandle(&gattRequest{c: c}) // nobody listens
	gattAnswered(h, 0, nil)
	if n != 3 || !deleted(h) {
		t.Fatalf("%d answers", n)
	}
}

// The end of a client, from each side: its handle goes once, and the adapter forgets it.
func TestGattClientEnds(t *testing.T) {
	a := &Adapter{clients: map[*GattClient]struct{}{}}
	start := func() *GattClient {
		c := &GattClient{Address: "00:11:22:33:44:55", a: a}
		c.h = cgo.NewHandle(c)
		a.clients[c] = struct{}{}
		return c
	}

	c := start() // the attempt fails
	h, heard := c.h, 0
	c.done = func(g *GattClient, err error) {
		if g != nil || !errors.Is(err, syscall.EHOSTDOWN) {
			t.Fatalf("got %v %v", g, err)
		}
		heard++
	}
	c.connected(nil, &Error{syscall.EHOSTDOWN, "no answer"})
	if heard != 1 || !deleted(h) || len(a.clients) != 0 || c.Connected() {
		t.Fatal("a failed attempt was kept")
	}

	c = start() // the device goes
	h = c.h
	c.OnDisconnect = func() {
		heard++
		c.Close() // nothing is left to close
		if err := c.Read(3, nil); !errors.Is(err, syscall.ENOTCONN) {
			t.Fatalf("got %v", err)
		}
	}
	c.disconnected()
	if heard != 2 || !deleted(h) || len(a.clients) != 0 {
		t.Fatal("a client that has gone was kept")
	}
	c.over() // and once more does no harm
}
