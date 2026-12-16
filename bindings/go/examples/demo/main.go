// SPDX-License-Identifier: BSD-2-Clause

// A program that uses every part of the package: it scans, advertises, listens and sends back
// what it gets, offers a GATT service, and with an address pairs with that device and connects
// to it. Needs root, or btshare's helper.
//
//	demo ADAPTER [DEVICE PSM]
//
// As a GATT client it connects to a device, prints what the device has, reads what can be read,
// and prints the notifications of about 6 seconds. RANDOM is the word "random", for a device with
// an LE random address.
//
//	demo gattc ADAPTER ADDRESS [RANDOM]
package main

import (
	"fmt"
	"os"
	"strconv"
	"time"

	btshare "github.com/remcovanmook/btshare/bindings/go"
)

func gattc(adapter, address string, random bool) int {
	bt, err := btshare.Join(btshare.Config{Name: "godemo", Adapter: adapter, OnAdapter: func(s string) { fmt.Println("adapter", s) }})
	if err != nil {
		fmt.Fprintln(os.Stderr, "demo:", err)
		return 1
	}
	defer bt.Leave()
	fmt.Printf("joined %s hci%d\n", bt.Address(), bt.Index())

	gone := false
	c, err := bt.GattConnectWait(btshare.GattTarget{Address: address, Random: random,
		OnNotify:     func(handle uint, data []byte) { fmt.Printf("notification of %#06x: %q\n", handle, data) },
		OnDisconnect: func() { gone = true; fmt.Println("the device has gone") },
	}, 40*time.Second)
	if err != nil {
		fmt.Println("gatt connect:", err)
		return 1
	}
	fmt.Printf("connected to %s, packets of %d bytes\n", c.Address, c.MTU())
	for _, ch := range c.Characteristics() {
		fmt.Printf("characteristic %#06x %s [%s] in service %s at %#06x\n", ch.Handle, ch.UUID, ch.Properties, ch.ServiceUUID, ch.ServiceHandle)
	}
	for _, d := range c.Descriptors() {
		fmt.Printf("descriptor %#06x %s of characteristic %#06x\n", d.Handle, d.UUID, d.Characteristic)
	}
	for _, ch := range c.Characteristics() {
		handle := ch.Handle
		if ch.Properties&btshare.PropRead != 0 {
			err := c.Read(handle, func(data []byte, err error) {
				if err != nil {
					fmt.Printf("read of %#06x: %v\n", handle, err)
				} else {
					fmt.Printf("read of %#06x: %q\n", handle, data)
				}
			})
			if err != nil {
				fmt.Printf("read of %#06x: %v\n", handle, err)
			}
		}
		if ch.Properties&(btshare.PropNotify|btshare.PropIndicate) != 0 {
			err := c.Subscribe(handle, true, func(err error) {
				if err != nil {
					fmt.Printf("subscription to %#06x: %v\n", handle, err)
				} else {
					fmt.Printf("subscribed to %#06x\n", handle)
				}
			})
			if err != nil {
				fmt.Printf("subscription to %#06x: %v\n", handle, err)
			}
		}
	}
	bt.Run(6*time.Second, func() bool { return gone })
	c.Close()
	bt.Run(200*time.Millisecond, nil) // the library ends the connection from here
	return 0
}

func main() {
	if len(os.Args) >= 4 && os.Args[1] == "gattc" {
		os.Exit(gattc(os.Args[2], os.Args[3], len(os.Args) >= 5 && os.Args[4] == "random"))
	}
	if len(os.Args) < 2 || os.Args[1] == "gattc" {
		fmt.Fprintln(os.Stderr, "usage: demo ADAPTER [DEVICE PSM]\n       demo gattc ADAPTER ADDRESS [random]")
		os.Exit(2)
	}
	bt, err := btshare.Join(btshare.Config{Name: "godemo", Adapter: os.Args[1], OnAdapter: func(s string) { fmt.Println("adapter", s) }})
	if err != nil {
		fmt.Fprintln(os.Stderr, "demo:", err)
		os.Exit(1)
	}
	defer bt.Leave()
	fmt.Printf("joined %s hci%d, keys for %d devices\n", bt.Address(), bt.Index(), bt.Keys())
	if _, err := btshare.Join(btshare.Config{Name: "godemo", Adapter: os.Args[1]}); err != nil {
		fmt.Println("a second join under the same name:", err)
	}

	names := map[string]string{}
	nus, _ := btshare.ParseUUID("6e400001-b5a3-f393-e0a9-e50e24dcca9e")
	scan, err := bt.Scan(btshare.Scan{Active: true, Service: nus, Found: func(d btshare.Device) {
		if d.Name() != "" || names[d.Address] == "" {
			names[d.Address] = d.Name()
		}
	}})
	if err != nil {
		fmt.Println("scan:", err)
	} else {
		bt.Run(6*time.Second, nil)
		scan.Remove()
		fmt.Println("scan found:", names)
	}

	if len(os.Args) >= 4 { // pair, connect, read what the device says
		psm, _ := strconv.ParseUint(os.Args[3], 0, 16)
		ch, err := bt.ConnectWait(btshare.Target{Address: os.Args[2], Number: uint(psm), Encrypted: true, Pair: true}, 60*time.Second)
		if err != nil {
			fmt.Println("connect:", err)
		} else {
			time.Sleep(500 * time.Millisecond)
			ch.Write([]byte("\r"))
			buf := make([]byte, 400)
			ch.SetReadDeadline(time.Now().Add(4 * time.Second))
			n, _ := ch.Read(buf)
			fmt.Printf("the device says: %q\n", buf[:n])
			ch.Close()
			fmt.Println("forget:", bt.Forget(os.Args[2]))
		}
		return
	}

	bt.Advertise(btshare.Advert{Name: "share-go", Connectable: true, MinMs: 100, MaxMs: 150,
		OnState: func(s string) { fmt.Println("advertisement:", s) }})
	lis, err := bt.Listen(btshare.Listen{Accepted: func(ch *os.File, peer string) {
		fmt.Println("connection from", peer)
		go func() { // a channel is an ordinary file: its own goroutine may read and write it
			defer ch.Close()
			buf := make([]byte, 400)
			ch.SetReadDeadline(time.Now().Add(5 * time.Second))
			if n, err := ch.Read(buf); err == nil {
				ch.Write(append([]byte("go says: "), buf[:n]...))
				time.Sleep(time.Second)
			}
		}()
	}})
	if err == nil {
		fmt.Printf("listening on PSM %#x\n", lis.Number())
	}
	value, subscribed, n := []byte("hello from go"), false, 0
	svc, err := bt.GattService(btshare.UUID16(0xff40), []btshare.Characteristic{
		{UUID: btshare.UUID16(0xff41),
			Read:  func(string) ([]byte, error) { return value, nil },
			Write: func(_ string, d []byte) error { value = d; return nil }},
		{UUID: btshare.UUID16(0xff42), Notify: true, Subscribed: func(_ string, on bool) { subscribed = on }},
	})
	if err != nil {
		fmt.Println("gatt:", err)
	}
	for end := time.Now().Add(25 * time.Second); time.Now().Before(end); {
		bt.Run(500*time.Millisecond, nil)
		if subscribed {
			n++
			svc.Notify(1, []byte(fmt.Sprintf("go %d", n)))
		}
	}
	fmt.Printf("the value here is now %q\n", value)
}
