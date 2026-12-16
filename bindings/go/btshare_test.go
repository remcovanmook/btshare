// SPDX-License-Identifier: BSD-2-Clause
package btshare

import (
	"errors"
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
