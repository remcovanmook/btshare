# How btshare was tested

Two kinds of test exist.

**Tests that need no Bluetooth** run on every push and pull request (`.github/workflows/ci.yml`), and locally with `make check` and the other `check-` targets. They cover claims, key files, the choice of an advertising slot, the scan filter, the layout of the header's structures as each module describes them, and calls that cannot work.

**Fuzz targets** give made-up bytes to the code that takes bytes from a device, with the address and undefined-behaviour sanitizers watching. There is one for the SDP server, one for the GATT server, one for the GATT client, one for the advertisements that a scan is given, and one for key files. `make fuzz` runs each for 30 seconds, or for `FUZZ_SECONDS`, and needs clang; `make -j5 fuzz` runs them at the same time. CI runs each for 20 seconds on every push and pull request. Examples of input are in `tests/corpus`. The section "Fuzzing" below says what they found and what they do not reach.

**Tests on a real adapter** were made by hand. This document records them: what was done and what happened. They are not repeated automatically, so a later change can break something here without CI noticing.

## Fuzzing

On an x86-64 machine with clang 21, all five targets ran for four minutes at the same time after the last change to the code, and found nothing more. Before that they found two things.

The first run of the GATT server's target found a write beyond a buffer on the stack, within seconds. A Prepare Write is answered with the packet itself, and the answer was made in a buffer of 247 bytes, the largest packet that the server agrees to. But the kernel passes whatever the channel takes, which is 672 bytes by default, so a device could send up to 517 bytes and have up to 270 of them written past the buffer. That needed no pairing, only a characteristic that can be written. The server now refuses every packet that is longer than the size agreed on. The input that found it is kept in `tests/corpus/gatt`.

A four-minute run of the GATT client's target found a read of one byte beyond the packet. While the client reads a device's table, the device says how long each entry of its answer is. With entries of one byte, the second byte of the last entry's handle was read from behind the packet. An answer with entries shorter than a handle now counts as the end of that part of the table. The input is kept in `tests/corpus/gattc`.

The targets do not reach everything:

- An encrypted link. The targets have no Bluetooth socket, so every link counts as not encrypted, and what a characteristic does for a paired device only is not run.
- A service that belongs to another program. The GATT server's target has its own services only, so nothing goes over a peer socket.
- The handover of the GATT server's place, which takes its input from another program on the same machine and not from a device.
- The kernel's own events, apart from the two that carry an advertisement.

## The setup

A ROCK 5B+ with kernel 6.1 and two adapters. The programs under test shared a Realtek USB adapter that nothing else used. The other adapter in the same machine ran `btconsole serve` and was the device they connected to, paired with and were heard by. SDP was read with BlueZ's `sdptool` from another machine.

Everything below is from this one kernel and this one adapter.

## The kernel's behaviour

Each "program" was a separate management socket or L2CAP socket; a pairing was made by btclient while two other sockets listened. For the GATT listener, handover and crash tests the roles were the other way round: separate processes listened on the Realtek adapter, and a test socket on the other adapter was the device that connected. The requests in those tests were plain ATT requests without encryption.

Not tested: other kernels, classic Bluetooth inquiry, extended advertising with more than four slots, and adapters with a filter in the controller.

## Joining and leaving

On the same ROCK 5B+ and adapter, with the `btshare` tool as the program:

- a join loaded a made-up key from a key file into the kernel
- a second join under the same name was refused; one under another name worked
- another program switched the adapter off and on: both events were reported, and the key stayed in the kernel
- a program that was killed left its claim behind; the next program to join removed it
- a scan filter with the claim of a program that had gone was removed from the kernel by the next join
- the adapter's USB driver was unbound and bound again: the program was told that the adapter had gone and come back, and the key was in the kernel again
- with another program holding the adapter on an HCI user channel, the join failed and said so
- a join as a normal user, with no helper installed, failed and said that it needs root
- on a machine that runs bluetoothd, a join was refused, and nothing was created in `/run`


## Advertising

A second adapter in the same machine listened, with a scan filter so that the kernel reported every advertisement and not one per address.

- two programs each added an advertisement, got slots 4 and 3, and both were heard
- a device connected through one of them: both were heard while it was connected and after it had gone
- another program removed all advertisements: both programs were told and both were heard again
- another program switched the adapter off and on: both reported "down", then "up", and were heard again
- with four programs, the fourth advertisement was reported as "down": the adapter refused it
- a fifth program was refused, with every slot claimed
- a program was killed: its advertisement stayed on air until the next program joined, and was gone after that
- after the programs had left, nothing was heard

## Scanning

- one program listened for everything and one for the service of `btconsole serve`: the first reported 22 devices in six seconds, the second the four boxes that were in range
- a third program asked actively for the same service: it got the four boxes with their names, in six reports over thirteen seconds
- another program switched the adapter off and on: the scans reported "down", then "up", and went on
- the adapter's USB driver was unbound and bound: the scans reported "down" and "up", and the filter was in the kernel again with its claim
- two listening programs were killed: their filters stayed in the kernel until the next program joined, and were gone after that
- an ordinary user, through the helper, ran the active scan with the same result

## Listening and connecting

The device at the other end was the `btconsole serve` on the second adapter, or a plain socket there.

- two programs listened, one of them an ordinary user, and got PSMs 0x80 and 0x81; a third was refused a number that was taken
- a device connected to both listeners and got back what it sent
- two RFCOMM listeners got channels 1 and 2 (no device connected to them: that needs a pairing)
- a listener accepted a connection after the adapter's USB driver had been unbound and bound
- with a key from a pairing in the key directory and none in the kernel, a program connected to the box's console over an encrypted L2CAP channel and over RFCOMM, and got its login prompt; an ordinary user did the same
- without the key file the connection failed, with "could not be encrypted"
- a PSM where nothing listens was reported as refused
- an address that is no device was reported as not answering, after thirty seconds
- two programs asked for the GATT channel to one device: the second was told that another program has it, while a third program opened the console channel on the same link
- an unencrypted channel to a plain listener connected, and data went both ways

The last two were first tested before the library brought the link up ahead of its request. Then the first request was lost each time, and the second, three seconds later, was answered. With the link brought up first, nothing was lost.

## Pairing

The box was the `btconsole serve` on the second adapter.

- a connection that asks for a pairing, with the box not in pairing mode: refused, in five seconds, and "bondable" was off again afterwards
- with the box in pairing mode: paired, the keys stored, and the console's login prompt came over the encrypted channel
- again: paired already, and connected
- RFCOMM to the box with the link key that the LE pairing had brought along
- `bts_forget`: the key file was gone, and an encrypted connection failed
- an ordinary user did the same through the helper; the key file it caused belongs to root and the user cannot read it
- with a pairing window open, a second program that wanted one was refused
- a device paired with this machine through the window, on its third attempt (the first two were lost on the way), and then used an encrypted L2CAP listener and an encrypted RFCOMM listener
- the window closed after its time, and "bondable" was off again

A fault this found: the management socket delivers the events of every adapter in the machine, and the library took the other adapter's keys for its own. It looks at its own adapter's events only now.

## SDP

Read with BlueZ's `sdptool` from another machine.

- two programs, one an ordinary user, each offered an RFCOMM service: both records were found, with their names and channels
- the program that served was killed: within seconds the other one served, through a listener that the helper opened, and its own record was the only one left

## GATT

The device was a test program on the second adapter that speaks ATT.

- two programs, root and an ordinary user, each offered a service: the device found both over one connection
- it read the holder's own value and the other program's, wrote the other program's and read it back
- it subscribed to a counter in each and got notifications from both
- the holder left: the device stayed connected, read the other program's value on the same connection, and went on getting its notifications; it was told that the table had changed, and found one service
- a third program came: the device was told, found its service, and read its value, passed on by a holder that is an ordinary user to an owner that is root
- the holder was killed: the device's connection broke, the third program became the holder, and the device connected again and read its value

## The helper

With the helper installed setuid root for the test user's group:

- a user outside the group could not join, and was told why
- a user in the group joined, with a key loaded from a key file that the user could not read
- the user's program advertised and was heard, and came back after a device had connected
- a root program advertised beside it and was killed; the user's next join removed its claim and its advertisement

After the helper's directories and its watching socket were made safe against a member of the group, on the same ROCK 5B+ with the helper setuid root for the group `bluetooth`:

- a user in the group joined and advertised; `/run/btshare` belonged to root with mode 0755, and the adapter's directory and those in it to root and the group with mode 2775
- the user could not move the adapter's directory aside, and could not make a link in `/run/btshare`
- the user put a link to a file in `/etc` in place of the helper's lock file: the next join was refused and said why, and the file in `/etc` was not made
- the user's program connected to the GATT server of `btconsole serve` on the other adapter and read its characteristics

After the lock for the keys was moved out of the adapter's directory, and files there were opened without waiting, with the same setup:

- a user in the group joined; the lock was `/run/btshare/.<adapter address>.keys.lock`, it belonged to root, and the user could not remove it
- the user made named pipes in `member`, `adv`, `sdp`, `gatt` and `interval`, and a link to `/etc/shadow` in `sdp`: the next join did not hang, listened on RFCOMM with a record, and removed the pipes; `btshare status` did not hang either
- the link stayed where it was, and was not read

The filter on the watching socket was tested on an x86-64 machine with kernel 7.0 and a CSR adapter, as root. Three commands were sent to the adapter: Read Local Name, LE Rand and LE Set Advertising Parameters. A socket made as before delivered all three and their answers. The socket with the filter delivered only the advertising command and its answer, and taking the filter off was refused.

`make check` covers the directories with a link in a directory's place. Its part for the helper's case, with a group, runs only as root, so CI skips it; it was run as root by hand.

Not tested: the clock after 24 days on a machine where `long` is 32 bits, and two adapters in two threads.

## The GATT client

With the `btshare` tool, against the `btconsole serve` on the second adapter, whose GATT server has four services:

- the client read the whole table: four services and nine characteristics, with packets of 247 bytes
- it read every readable characteristic; the one that asks for encryption was refused with the device's error code
- with a pairing first: that characteristic was read, and a subscription brought the box's console as notifications, down to its login prompt
- again without pairing: the stored key was used
- a second program that asked to be GATT client of the same device was told that another program has the channel

One attempt against another machine, whose GATT server is bluetoothd, ended before the services were read. The cause was not looked for.

## The bleak backend

With bleak 0.22.3 and with bleak 3.1.0, each time with no bluetoothd running, through bleak's own interface. The two versions differ in what a backend looks like, and the backend serves both:

- `BleakScanner.discover` with a service UUID found the four boxes with their names; without a filter and only listening it found 23 devices, 15 of them with manufacturer data
- `BleakScanner.find_device_by_address` found the box
- `BleakClient` connected, listed four services, and read the device name
- a characteristic that asks for encryption raised a `BleakError`
- with a pairing: it read that characteristic, `start_notify` and `write_gatt_char` brought the box's login prompt as notifications, and `unpair` and `disconnect` worked, with the disconnected callback called

## btclient

btclient uses the library to join, scan and pair. Its tests are in bt-console's `btclient/README.md`. They include a pairing straight after a scan, which is the case that showed the lost first request most clearly.

## The modules for other languages

Each module has a demo program that uses every part of it (`examples/` in its directory; for Python the test was a script of the same shape). Each was run on the same adapter, against the second adapter and its `btconsole serve`, and each passed:

- join; a second join under the same name was refused with the library's message
- an active scan for the service of `btconsole serve` found the four boxes in range, with their names
- advertise and listen: a device connected, sent a line and got it back
- a GATT service: the device found it, read a value, wrote it and read it back, subscribed and got notifications
- pair with the box, open an encrypted channel to its console, forget the pairing

Python also ran with asyncio: a connection attempt and a scan in one loop.

Go and Rust were cross-compiled to static binaries. The Node addon was built against Node 22's headers and ran under Node 20.

Not tested from any module: a pairing window, RFCOMM, and a normal user through the helper.

### Closing a channel

The library records every channel it hands out until `bts_disconnect()`. The modules for Python, Node.js, Lua, Rust and Go closed a channel themselves, so the record stayed until the adapter was left. Two things changed. The library now notices a channel that was closed without it, within two seconds, and ends the record then. And four modules close through the library, so that it happens at once: Python and Node.js when the socket or `Channel` is closed, Lua with `bt:disconnect(fd)` and Rust with `adapter.disconnect(channel)`. A Go channel is an `*os.File`, which closes by itself, so Go relies on the library noticing.

Tested on a real adapter for Python and Go, each with a program that connected over L2CAP to `btshare listen` on the ROCK 5B+ and stayed joined:

- Python: the record in `use/` was there while the channel was open and gone after `sock.close()`
- Go: the record was still there right after `Close()`, and gone after three more seconds of `Run()`

For Node.js, Lua and Rust the modules' own checks pass, which need no Bluetooth and open no channel. `make check` covers the library's part with a socket of another kind: a descriptor that was closed, and one whose number another socket has since been given.

Changed in the same round and not tested beyond the modules' checks: the MicroPython module keeps a call that waits for its answer until the library has answered it, also after the client was closed; the Node.js module frees what it kept for an adapter's items when the adapter is left; the bleak backend follows a second `asyncio.run()`; the Bluedroid layer frees the list of handles after the event that carries it.

## Programs for other stacks

Each layer in `compat/` was tested with examples of its stack, built from their own sources. The example ran on the spare adapter, and a GATT client on another machine connected to it.

NimBLE, with ESP-IDF's `bleprph`:

- the example registered its service, got its handles, and advertised
- the client read the characteristic, wrote it and read the new value back
- the client subscribed, wrote again, and got the notification that the example sends on a write
- the example reported the connection, the subscription with its old and new state, and the disconnection
- the example started advertising again after the disconnection, and a second connection went the same way

NimBLE again, with a small program of our own that has a service without characteristics and one with, stops from its sync callback and runs a second time:

- both services were registered with a handle that the table has; the layer as it was gave the empty one 65534
- the stop from the sync callback ended the run; the layer as it was lost it, and the program ran until it was killed
- in the second run the program still had its two services in `gatt/`. The layer as it was adds them a second time; that is from reading its code and was not seen, because its first run did not end

Bluedroid, with ESP-IDF's `gatt_server` and `gatt_server_service_table`:

- both examples got their events in the order an ESP32 gives them, and the handles an ESP32 gives (40, 42, 43, and 44, 46, 47 for a second service)
- `gatt_server`: two services of two applications; reads answered by the program; writes; a subscription arrived as a write of the descriptor, and the example's notification reached the client
- `gatt_server_service_table`: a service from a table; a value that the stack answers itself was read, written and read back with the new value; a subscription and the notification; a read-only and a write-only characteristic

Pairing, with a GATT client on the other machine that pairs through btshare:

- NimBLE, `bleprph` with its encryption setting on: without a pairing the read, write and subscription were refused; with one, the example got the encryption change event and reported the link as encrypted and bonded, and the client read the characteristic and subscribed
- Bluedroid, `gatt_security_server`: the example got the authentication-complete event with success, and the client read its characteristics and subscribed
- in both the key was stored by btshare on the example's side

Not tested: scanning from either layer.

One adapter could not be used for this. Pairing from a CSR USB dongle on the other machine got no answer to the pairing request, three times on one link, and the same with btshare's own pairing window in place of a layer. From that machine's built-in adapter it worked at once. The cause is open.

That attempt found a fault in the library, which is corrected: a GATT client that pairs now brings the link up before the pairing, as a channel does. Before, the pairing request was the first packet on a new link, and trying again ended the link. The GATT client's test with a pairing, against the box, passed again after the change.

## Keys, pairing, links and the interval

The functions that a program needs to replace a daemon of its own. The tool has a command for each. The programs ran on the spare adapter, and the device was the other machine's built-in adapter with btshare's GATT client, or a plain GATT client where no pairing was wanted.

What keys a device has:

- before a pairing: no key for classic Bluetooth, none for LE
- after a pairing over LE: a key for LE and one for classic Bluetooth, which the kernel derives from it; both of 16 bytes, with Secure Connections, not authenticated
- after the device was forgotten: none again

Asking before a key is stored:

- a first pairing: the program was asked, told that the pairing made keys for classic and LE and that the device had none, and said yes; the key was stored
- a second pairing of the same device, with a window that gives a device one key only: the program was told the device had both keys and said no. The key was not stored, the stored keys stayed as they were, and the device's link was ended
- with a window that takes every pairing: the second pairing was stored, and reported a second time

A discoverable window, and the settings after the adapter comes back:

- with a discoverable window and an RFCOMM listener, the adapter was connectable, discoverable and bondable
- the adapter was taken away and given back (USB unbind and bind): the three were on again
- after both programs left, discoverable was off

Service Changed kept with the bond:

- a paired device subscribed to Service Changed: a record with the table's sum was written beside its keys
- while the device was away, another program added a service. When the device came back, it got the indication right after its link was encrypted, and the record had the new sum
- it came back once more with nothing changed: no indication

A notification to one device:

- with the subscription the program was told that a notification to the device holds 244 bytes, also when the program was not the holder
- two programs each sent a count to the device by its address, one of them through the other as holder; the device got both

Not tested: two devices subscribed at once, where one must not get the other's.

Ending a link nobody uses:

- a device was connected and had subscribed to nothing. A program recorded a use of it and took it back after six seconds: the link ended
- the same while the device had subscribed to a service of another program: the link stayed, and the notifications went on
- forgetting a device with its links: the link ended at once, and its keys were gone

The LE connection interval, read from the kernel's debug files:

- one program wanted 30 to 60 ms: the adapter had that
- a second wanted 15 ms: the adapter had 15 ms
- the second left: 30 to 60 ms again; the first left: the kernel's own, 30 to 50 ms
- a program that wanted 15 ms was killed: the adapter kept 15 ms until the next program joined, which put back the kernel's own

Two programs that joined at the same moment: one was refused as if bluetoothd had the adapter, because each saw the other's test of the SDP server's PSM. The test is now repeated before it is believed.

Tested without an adapter only (`make check`): forgetting a device whose keys are in bluetoothd's directory, and a store that keeps the other kind of link's keys. Not tested: a key list too long for one command, and the new helper actions for a program that is not root.

## Keys that were not made in a pairing

`bts_set_keys`, called by btconsole on a ROCK 5B+ (Realtek adapter, kernel 6.1), with an Intel adapter on another machine as the other side. Both sides had the same LE key and had not paired:

- A stored key: the devices connected with an encrypted link, and the capture has no pairing messages.
- A key that is not stored, given to a device after it had connected: accepted in nine first connections out of ten. The tenth lost its first packet in the kernel, before any key was used.
- After `bts_forget`, the device was refused.

`make check` tests the files, the claims and what the kernel is asked to load, against a stand-in for the kernel. Not tested over the air: a classic key, a device with a static random address, and two programs that give keys on one adapter.

## A Mac and GATT over classic Bluetooth

A Mac can run GATT over a classic link, on PSM 31, and btshare serves GATT over LE only. What a Mac does about that was watched from the box's side, with the macOS client of bt-console.

A Mac that had never seen the adapter, against an RFCOMM listener, a GATT service and a discoverable pairing window:

- it paired over classic Bluetooth on its first RFCOMM attempt, dropped the link, and connected on its second; it asked for the SDP server and for RFCOMM, and never for PSM 31
- with that RFCOMM session held open, it reached the GATT service over a new LE link, and again asked for nothing on PSM 31

A Mac that had paired with a machine while bluetoothd served it, against that machine served by btshare for a minute with bluetoothd's keys:

- after the link was encrypted the Mac asked for PSM 23 and PSM 31, was refused both, and asked for nothing more: no RFCOMM. The idle link was dropped four seconds later, the Mac tried once more, and gave up after 30 seconds

That Mac's pairing with that machine had been made over LE: its file had a long-term key and an identity key beside the link key. So it is not the pairing over LE that keeps a Mac away from PSM 31.

A Mac that paired over LE with a machine that btshare served from the start, through an encrypted GATT characteristic, which is how bt-console's client pairs a Mac:

- the pairing made a key for LE and, from it, one for classic Bluetooth
- an RFCOMM session then opened at the first attempt: the Mac asked for the SDP server and for RFCOMM, and not for PSM 31
- with that session held open, the Mac reached the GATT service over a new LE link, encrypted, and asked for nothing on PSM 31

So the request for PSM 31 follows from what the Mac learned of a machine while bluetoothd served it, which offers GATT over classic Bluetooth in its service records. A Mac that pairs with a btshare machine does not ask. A machine that moves from bluetoothd to btshare loses the Macs that knew it until they forget it and pair again. Answering on PSM 31 in the holder would avoid that, and is not planned.

That test showed that one pairing can reach the program in two parts, the key for LE first and the one for classic Bluetooth after it. A window that gives a device one key only would have refused the second part of its own pairing. A window's program is now asked once for a device while its link is up. On the adapter afterwards: a first pairing was taken, and a second one of the same device, on a new link, was refused.

In that last test two programs were started at the same moment on an adapter that was off, and one failed to switch it on. That is open.

## The GATT client: descriptors, long writes, bluetoothd

- against a machine whose GATT server is bluetoothd: the table was read every time in nine runs (10 characteristics, 2 descriptors), the values were read, and the characteristic that wants encryption was refused. The one earlier failure against it did not come back, and its cause was not found
- descriptors: the client listed the descriptors of bluetoothd's table and of btshare's own, each with its characteristic
- a value of 400 bytes was written in parts to a btshare server, which gave its program the whole value in one write, and it was read back the same

The server's part of that, a write that comes in parts, is new with it.

## The GATT client in every language

A GATT server ran on the spare adapter (the tool's service, with a value to read and a counter that notifies). On the other machine each module's example connected to it as a GATT client, in turn: Lua, Go, Rust, Node.js and MicroPython, and the C tool before them. Each one:

- read the device's table and printed its characteristics and its two descriptors
- read the three readable values, with the right content
- subscribed to the counter and printed its notifications

Python, through the bleak backend with bleak 3.1: the descriptors were listed with their characteristics, the one a device subscribes with was read as 0000, and as 0100 after `start_notify`.

Not tested on an adapter in these modules: a write, a pairing, a device that ends the connection, and leaving with requests still waiting. The modules' own tests, which need no adapter, cover a client that is closed or gone.

The Lua module let an item that was removed after its adapter was left reach memory the library had freed. An adapter now lets go of its items when it is left.

## A record for a socket of the program's own, and a use that is dropped

Both were tested through `btconsole serve` with its share backend, which listens with sockets of its own: its Serial Port record was published with the record item, and a client found the channel and opened it. A use that it had recorded for a paired device was dropped when the link went, and taken back with the link's end when the daemon wanted the link gone.
