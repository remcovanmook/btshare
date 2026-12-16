# Sharing a Bluetooth adapter without a daemon

This is a draft. It describes how several programs can use one Bluetooth adapter on Linux at the same time, with no bluetoothd, no D-Bus and no other program in charge. The kernel does most of the work already. What is missing is a set of rules, because the kernel's interfaces let any program undo what another one did, and a place where the programs can see each other's claims. That place is a directory in `/run`.

The document has three parts:

- **What the kernel does.** Each statement there was tested with two or three programs on one adapter. The test setup is at the end.
- **The rules.** They follow from the test results.
- **Coordination through `/run`** and **the library's interface.** This is a design. Of it, joining and leaving are built and tested; the rest is not.

The intention is that a program gets all of this from a library, and does not implement the rules itself.

## What the kernel does

### Shared without any rules

| Thing | Result |
|---|---|
| Management socket | Any number of programs can open it. Every program receives every event. |
| Scan results | A scan started by one program reports its devices to all programs. |
| Links | A second program can open a channel on a link that another program made. The link stays up until the last channel closes, and goes down about two seconds later. |
| L2CAP PSMs, RFCOMM channels | Each program listens on its own. The kernel refuses a second listener on the same number. |
| SDP server (PSM 1) | The kernel refuses a second listener. |
| GATT client | The kernel allows one program to hold the ATT channel to a given device. A second program gets "Device or resource busy". Other channels to that device still work. |

### Shared, but one program can break it for the others

| Thing | Result |
|---|---|
| Starting a scan | While a scan runs, a second start is refused as busy. |
| Stopping a scan | Any program can stop a scan that another program started. |
| Advertising | The adapter has a small number of slots (four on the test adapter). Two programs each added an advertisement and both went on air in turn. A program that adds to a slot that is in use replaces the other program's advertisement, and the other program is not told. "Remove all" removes everyone's. |
| Scan filters (advertisement monitors) | Each program can add its own. Any program can remove another's. |
| Settings | Power, bondable, connectable and the rest are one set for the adapter. Any program can change them. The others are told. |
| Keys | A program cannot add one key. It can only load a whole list, which replaces what the kernel had. Loading does not disturb a link that is up. |
| Power off | Any program can switch the adapter off. The others are told. The kernel keeps the keys. |
| Disconnect | A disconnect through the management socket closes every program's channels to that device. |
| Pairing | Every program receives the request to confirm a pairing, and the kernel accepts the answer from any of them. Every program also receives the new keys. |
| GATT server | The kernel accepts several listeners on the ATT channel. Every new connection goes to the program that started listening last, whatever address it listens on. When that one closes, connections go to the one before it. |
| Advertising after a connection | On the test adapter an advertisement was gone from its slot after a device had connected through it. No event reported this. |

### Not shared at all

A program that opens the adapter on an HCI user channel has it to itself. The kernel's Bluetooth support cannot use the adapter until that program lets go.

### Left behind when a program exits

Advertisements, scan filters, a running scan, settings and loaded keys all stay as they were when the program that set them exits or crashes.

## The rules

A program that follows these rules can run next to any other program that follows them.

1. **Use the kernel's sockets and the management socket.** Never open an HCI user channel.
2. **Only switch things on.** A program may power the adapter on and enable LE, simple pairing and Secure Connections. It never powers the adapter off and never disables a setting.
3. **Change a temporary setting only for as long as needed, then put back the value it had.** This applies to bondable, connectable and discoverable.
4. **Keep all keys in one shared directory**, in bluetoothd's file format, one directory per adapter and device.
5. **Load every key in the directory, never a part.** A program that needs keys in the kernel loads all of them, because a load replaces the kernel's list. It does this before each connection, because another program may have replaced the kernel's list in the meantime.
6. **Take the directory's lock** while loading keys and while pairing and storing a new key. Without the lock, a load that started before a pairing ended would drop the new key from the kernel.
7. **Answer only your own pairing.** The program that starts a pairing answers the confirmation request for that device and stores its keys. No program answers for a device it did not ask to pair with.
8. **If a scan is refused as busy, listen to the scan that is running.** Never stop a scan that another program started.
9. **For an advertisement, claim a free slot first** (see below). Never use "remove all". Remove your own slot before exiting. After a device has connected, check that the advertisement is still there and add it again if not.
10. **Claim your scan filters and remove only your own.** Remove them before exiting.
11. **Close your channels; never disconnect the device.** The kernel ends the link when nobody uses it.

## Coordination through `/run`

The rules above need a few facts that the kernel does not keep: who owns an advertising slot, who is pairing, which services the machine offers. The programs keep these as files in one directory per adapter:

```
/run/btshare/<adapter address>/
    keys.lock          the lock for loading and storing keys
    member/<name>      claims: one per program that has joined
    pairing            claim: this program answers pairing requests now
    adv/1 ... adv/N    claims: one per advertising slot
    monitor/<handle>   claims: one per scan filter
    sdp/<name>         one SDP record per file
    gatt/<name>        the description of one program's GATT services
    peer/<name>        one socket per program
```

The directory is named after the adapter's address, because the kernel can give an adapter a new number after a USB reset.

### Claims

A claim is a file that a program creates with "fail if it exists" and then keeps locked (`flock`) for as long as it runs. The file contains the program's name.

- Creating the file is atomic, so two programs cannot claim the same advertising slot.
- The kernel releases the lock when the program exits, also when it crashes. A claim file whose lock is free belongs to a program that is gone. The program that notices this removes the file and what the claim stood for: the advertisement in that slot, or that scan filter.

The `pairing` claim says which program answers confirmation requests and stores the keys while a pairing is under way or a pairing window is open. Programs without the claim ignore those requests.

### Roles: SDP server and GATT server

Two jobs can only be done by one program at a time: the SDP server on PSM 1 and the GATT server on the ATT channel. Any program that publishes an SDP record or a GATT service is able to do the job, because the code for it is in the library. The programs decide between themselves who does it:

1. A program that publishes something tries to listen on the channel.
2. If that works, it holds the role. It serves what every program has published in `sdp/` or `gatt/`, not only its own.
3. If the channel is taken, another program holds the role. The program does nothing more, apart from trying again every second or two.
4. When the holder exits, the first program whose next attempt succeeds is the new holder.

A program that publishes nothing never tries. A client that connects out for a minute does not become the machine's GATT server.

For SDP the kernel enforces a single listener, so step 1 decides the election by itself. For the ATT channel it does not: a program that starts listening takes all new connections away from the one that was listening before. So for GATT the order is the other way round. A program first takes the `gatt-holder` claim, and only the program that has the claim listens.

### SDP

An SDP record does not change while a program runs. Each program writes its record to a file in `sdp/` and removes it before exiting. The holder serves all the files and reads the directory again when it changes. The file is a claim like the others: the program keeps it locked, so a record whose owner has gone can be recognised and removed.

### GATT

GATT has a part that does not change and a part that does.

**The description of the services** does not change: which services and characteristics there are, their UUIDs, properties, handles and the security they require. Each program writes this to a file in `gatt/`. The holder answers every discovery request from these files. It has to do this itself, because a discovery request covers the whole range of handles and cannot be passed to one owner.

**The values** change. A read, a write or a notification concerns one handle, and a handle has one owner. The holder connects to the owner's socket in `peer/` and forwards:

- from holder to owner: the address of the device and the security of its link, the operation, the handle and the data
- from owner to holder: the value or an error, and a notification whenever the owner has one

The holder enforces the security that the description asks for. It does not need to know what a characteristic means.

Because the owners listen and the holder connects:

- A new holder connects to the same sockets. An owner does not need to know who the holder is.
- If an owner has gone, its socket no longer answers and the lock on its file in `gatt/` is free. The holder removes its services from the table and tells the connected devices that the table has changed.
- On a machine with one program that publishes GATT services, that program is holder and owner at once, and nothing is forwarded.

**Handles.** A device may remember the handles of a service (macOS does for a paired device). The handles that a service was given are therefore kept on disk, next to the keys, so that every holder builds the same table.

### The peer socket as a control channel

The socket in `peer/` is not only for GATT values. It is the one place where the programs on an adapter can talk to each other, so it also carries the messages they need to work together:

- **Handing over a role.** A holder that is about to exit says so to the next program and passes it the listening socket and the sockets of the links that are up, together with what it knows about each link (its MTU, its subscriptions). A Unix socket can carry open sockets from one process to another. The devices that are connected notice nothing. This was tested: a device's next request on the same link was answered by the second program, and so was a new connection on the listening socket that was passed.
- **Keys changed.** A program that stored a new key tells the others, so that each can load the list again.
- **Asking before a change that affects everyone**, such as switching the adapter off. The others can close their links first, or say that they are busy.
- **Status.** A tool can ask each program what it has claimed and published.

A program that only connects out does not need a socket. It follows the rules and takes the key lock, and that is all.

## The library's interface

This is a first proposal. A program does not deal with the rules, the claims or the roles. It links the library and uses six calls. `include/btshare.h` has the ones that exist: so far `bts_join`, `bts_leave` and the two for the event loop.

```c
struct bts;        /* an adapter that this program has joined */
struct bts_item;   /* one thing that this program has added */

/* join and leave */
struct bts *bts_join(const struct bts_config *config);   /* name, adapter, events */
void        bts_leave(struct bts *b);

/* add and remove */
struct bts_item *bts_add(struct bts *b, const struct bts_spec *spec);
void             bts_remove(struct bts_item *item);

/* connect and disconnect */
int  bts_connect(struct bts *b, const struct bts_target *target);
void bts_disconnect(struct bts *b, int fd);

/* the program's event loop */
int  bts_fd(struct bts *b);
int  bts_dispatch(struct bts *b);
```

### Join and leave

`bts_join` makes the program a participant on one adapter, under a name that is unique on the machine. It does the following:

1. It opens the management socket and creates the directory in `/run` if needed.
2. It claims its name in `member/`.
3. It takes the key lock and loads all keys.
4. It enables LE, simple pairing and Secure Connections if they are off, and switches the adapter on.
5. It removes the claims of programs that have gone, and what those claims stood for.

If the adapter is unplugged and comes back, also under another number, the library does steps 3 and 4 again and tells the program.

`bts_leave` removes everything the program added, hands over a role if it holds one, and closes its sockets. A program that crashes has not left; the next program to join cleans up after it.

### Add and remove

`bts_add` publishes one thing and returns an item. `bts_remove` takes it away again. The kinds of thing:

| Kind | What the program gives | What the library does |
|---|---|---|
| Advertisement | The data, and whether devices may connect | Claims a slot, adds the advertisement, adds it again after a connection |
| Scan | A filter and a function to call for each device found | Adds a scan filter, or starts a scan, or listens to one that is running |
| Listener | An L2CAP PSM or an RFCOMM channel (or "pick a free one"), the security it requires, and a function to call with each new connection | Listens, and passes each accepted socket to the program |
| RFCOMM service | A listener, plus a service UUID and name | Also publishes the SDP record, and stands for the SDP server role |
| GATT service | The services and characteristics, and functions for read and write | Publishes the description, opens the peer socket, and stands for the GATT server role |
| Pairing window | A duration, and optionally a function that decides on each request | Takes the pairing claim, switches bondable on for that time, answers requests and stores the keys |

Whether the program is the holder of a role is not visible to it. Its read and write functions are called in the same way in both cases.

A GATT service needs one call beyond these six, to send a notification: `bts_notify(item, characteristic, data, length)`.

### Connect and disconnect

`bts_connect` opens a channel to another device and returns a socket. The target names the device, the kind of channel (an L2CAP PSM, an RFCOMM channel or the GATT channel) and the security wanted. The library loads the keys first. If the target asks for it and there is no key for the device, it pairs first, under the pairing claim.

The socket is an ordinary kernel socket. The program reads, writes and polls it itself, and the library is not in the path of the data.

`bts_disconnect` closes the socket. The kernel ends the link when no program has a channel on it any more. There is no call that ends a link.

### The event loop

The library starts no threads and never blocks. `bts_fd` gives one file descriptor that the program adds to its own poll loop. When it is readable, the program calls `bts_dispatch`, and the library calls the program's functions from there.

`bts_events` holds the functions for things that no single item covers: the adapter has gone or come back, and the keys have changed.

### What the interface leaves out

- **A GATT client.** `bts_connect` gives the raw GATT channel. Discovering services and reading characteristics is a layer above. The kernel gives the GATT channel to one program per device, so two programs cannot both be GATT clients of the same device.
- **Changing settings** such as the adapter's name. These are one per adapter, and the rules say to leave them alone.
- **Removing a pairing.** It needs a call of its own, because it also has to tell the other programs.

## What this does not solve

- **A holder that crashes takes the live GATT sessions with it.** The ATT channel of a link belongs to the holder's process. A handover (above) avoids the loss; a crash cannot. In the tests a crash had one of two results:
  - The device had only the GATT channel open. The link went down about four seconds after the crash. The device connected again and reached the new holder.
  - The device also had another program's channel open. The link stayed up, and GATT on it stayed dead: the device's requests got no answer from the new holder, and the device could not open the GATT channel again on that link. It works again only after the link has gone down. A new holder that took over after a crash may have to disconnect such devices, which is the one exception to rule 11.
- **Accepting a pairing needs a running program.** A device can only pair with the machine while some program holds the `pairing` claim.
- **A program that ignores the rules can still break the others.** The kernel does not check who a slot, a filter or a scan belongs to, and anyone who can write in the directory can publish a service.

## Where btconsole and btclient stand

Neither follows the rules yet. Both assume they are the only program on the adapter.

btclient:

- It refuses to scan and pair when an SDP server is running, on the assumption that the other program does not share. Under these rules it could do both.
- It switches bondable off and sets the pairing capability when it starts (rule 3).
- When a pairing attempt hangs, it disconnects the device before the next attempt (rule 11).
- It keeps its keys in its own directory and takes no lock (rules 4 and 6).

`btconsole serve` with its own backend:

- It removes all advertisements when it starts and always uses slot 1 (rule 9).
- It switches bondable, connectable and discoverable off when it starts (rule 3).
- It loads the keys from `/var/lib/bluetooth` without a lock (rule 6).
- It answers every confirmation request on the adapter, and refuses when its pairing mode is closed (rule 7). A pairing that another program starts on the same adapter would be refused by it.

## Open points

- **The shared key directory.** The library uses `/var/lib/btshare` and also reads `/var/lib/bluetooth`. The second is the obvious place for everything, but some systems start bluetoothd when they find a pairing there (the ESP32-S31 Linux image does).
- **Advertisements on the test adapter.** Later in the tests the adapter stopped keeping advertisements at all: adding one was accepted, and the slot was empty straight after (the kernel logged "Unexpected advertising set terminated event"). Replugging the adapter did not change it. The cause is not known.
- **The formats** of the files in `sdp/` and `gatt/`, and the messages on the peer socket.
- **bluetoothd.** It follows none of these rules. A machine either runs bluetoothd or uses this model.
- **Why the advertisement disappears after a connection** on the test adapter, and whether other adapters do the same.
- **Whether a running scan ends by itself** when the program that started it has exited. In the test it was still running three seconds later.

## How the kernel's behaviour was tested

A ROCK 5B+ with kernel 6.1 and two adapters. The programs under test shared a Realtek USB adapter that nothing else used. The other adapter in the same machine ran `btconsole serve` and was the device they connected to, paired with and were heard by. Each "program" was a separate management socket or L2CAP socket; a pairing was made by btclient while two other sockets listened. For the GATT listener, handover and crash tests the roles were the other way round: separate processes listened on the Realtek adapter, and a test socket on the other adapter was the device that connected. The requests in those tests were plain ATT requests without encryption.

Not tested: other kernels, classic Bluetooth inquiry, extended advertising with more than four slots, and adapters with a filter in the controller.

## How joining and leaving were tested

On the same ROCK 5B+ and adapter, with the `btshare` tool as the program:

- a join loaded a made-up key from a key file into the kernel
- a second join under the same name was refused; one under another name worked
- another program switched the adapter off and on: both events were reported, and the key stayed in the kernel
- a program that was killed left its claim behind; the next program to join removed it
- a scan filter with the claim of a program that had gone was removed from the kernel by the next join
- the adapter's USB driver was unbound and bound again: the program was told that the adapter had gone and come back, and the key was in the kernel again
- with another program holding the adapter on an HCI user channel, the join failed and said so
- a join as a normal user failed and said that it needs root

Not tested: removing a dead program's advertisement. The claim was removed, but the test adapter did not keep the advertisement long enough to see it go.
