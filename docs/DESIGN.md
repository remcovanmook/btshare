# Sharing a Bluetooth adapter without a daemon

This is a draft. It describes how several programs can use one Bluetooth adapter on Linux at the same time, with no bluetoothd, no D-Bus and no other program in charge. The kernel does most of the work already. What is missing is a set of rules, because the kernel's interfaces let any program undo what another one did, and a place where the programs can see each other's claims. That place is a directory in `/run`.

The document has three parts:

- **What the kernel does.** Each statement there was tested with two or three programs on one adapter. The test setup is at the end.
- **The rules.** They follow from the test results.
- **Coordination through `/run`** and **the library's interface.** These began as a design and are now built and tested, except where a section says otherwise. "Open points" lists what is missing.

The intention is that a program gets all of this from a library, and does not implement the rules itself.

## What the kernel does

### Shared without any rules

| Thing | Result |
|---|---|
| Management socket | Any number of programs can open it. Every program receives every event. |
| Scan results | A scan started by one program reports its devices to all programs. |
| Links | A second program can open a channel on a link that another program made. The link stays up until the last channel closes, and goes down about two seconds later. |
| L2CAP PSMs, RFCOMM channels | Each program listens on its own. The kernel refuses a second listener on the same number. A listener goes on working after the adapter was unplugged and plugged in. Listening and connecting need no rights. |
| SDP server (PSM 1) | The kernel refuses a second listener. |
| GATT client | The kernel allows one program to hold the ATT channel to a given device. A second program gets "Device or resource busy". Other channels to that device still work. |

### Shared, but one program can break it for the others

| Thing | Result |
|---|---|
| Starting a scan | While a scan runs, a second start is refused as busy. |
| Stopping a scan | Any program can stop a scan that another program started. |
| The end of a scan | A scan that a program starts ends by itself after about ten seconds. It asks each device for its scan response, which is where a device's name often is. |
| Scan filters and what they filter | A filter keeps the adapter listening for as long as the filter exists. On an adapter that does not filter by itself, the kernel then reports every advertisement to every program, whatever the filters say: a filter that matched nothing still brought every device. Listening does not ask for scan responses, so few devices come with a name (2 of 20 in the test, against 7 of 22 in a ten-second scan). |
| What a filter survives | A power cycle: the adapter listens again when it is on. Not the unplugging of the adapter. |
| Advertising | The adapter has a small number of slots. Two programs each added an advertisement and both went on air. A program that adds to a slot that is in use replaces the other program's advertisement, and the other program is not told. "Remove all" removes everyone's, and they are told. |
| The list of slots in use | It cannot be relied on. The kernel leaves out every slot whose number is higher than the count of slots in use: a single advertisement in slot 2 is on air and not in the list. |
| The number of slots | The kernel said four for the test adapter. The adapter itself refused the fourth advertisement. The kernel accepted it all the same and reported nothing. |
| Connectable | If the adapter's "connectable" setting is on, every advertisement is connectable, also one that was added as not connectable. |
| Scan filters (advertisement monitors) | Each program can add its own. Any program can remove another's. A filter outlives the program that added it. |
| Settings | Power, bondable, connectable and the rest are one set for the adapter. Any program can change them. The others are told. |
| Keys | A program cannot add one key. It can only load a whole list, which replaces what the kernel had. Loading does not disturb a link that is up. |
| Power off | Any program can switch the adapter off. The others are told. The kernel keeps the keys. |
| Disconnect | A disconnect through the management socket closes every program's channels to that device. |
| Pairing | Every program receives the request to confirm a pairing, and the kernel accepts the answer from any of them. Every program also receives the new keys. |
| GATT server | The kernel accepts several listeners on the ATT channel. Every new connection goes to the program that started listening last, whatever address it listens on. When that one closes, connections go to the one before it. |
| Advertising after a connection | A device that connects through an advertisement ends it. The kernel does not start it again after the disconnect (it tries to start slot 0 instead), and no event reports this. The slot still exists, and adding the advertisement again starts it, also while the device is still connected. |
| Power off | The kernel removes every advertisement and tells the programs. |

### Not the kernel's doing, but met in every test

A device can lose the first request on a new link. It happened to channel requests, to pairings and to GATT requests, in both directions between the two adapters of the test machine. The box in the tests (Linux 6.1, a USB adapter) did so nearly every time for a channel without encryption: its kernel logged "ACL packet for unknown connection handle" and never answered. The link is up then, and the program that asked waits until the kernel gives up, which takes far longer than anyone would wait. A second request on the same link is answered at once. A request for an encrypted channel was not lost, because the link is encrypted first and that takes long enough.

What is lost is the packet that arrives as the link comes up: the receiving kernel gets it before it knows of the link. When the link was brought up first and the request sent a fifth of a second later, nothing was lost: a pairing straight after a scan, which had failed three times in a row before, worked at once.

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
8. **If a scan is refused as busy, listen to the scan that is running.** Never stop a scan, also not your own: it ends by itself, and another program may be waiting for its results. Filter what you receive yourself, because the kernel may report everything.
9. **For an advertisement, claim a slot first** (see below), from the highest number down. Programs that do not follow these rules start at slot 1. Never use "remove all". Remove your own slot before exiting.
10. **Keep your advertisement up yourself.** Add it again when a device has connected through it, when another program removed it, when the adapter refused it and when the adapter was switched on again. The kernel's answer to adding one says only that it noted the slot; whether the adapter took it shows in the traffic between the kernel and the adapter.
11. **Claim your scan filters and remove only your own.** Remove them before exiting.
12. **Close your channels; never disconnect the device.** The kernel ends the link when nobody uses it.
13. **Bring a link up before asking for something on it.** Open the GATT channel to the device, which takes no packet, and make the request a moment later. A request that goes out as the link comes up can be lost.
14. **When a link is up and a request still has no answer after a few seconds, ask again.**

## Who may use Bluetooth

The kernel has no "Bluetooth right" and no group for it. Tested as an ordinary user:

- Connecting and listening on Bluetooth sockets needs no rights. Neither does reading an adapter's settings.
- Everything that changes an adapter through the management socket needs the capability `CAP_NET_ADMIN`. A scan and the bondable setting were both refused. An ordinary user's socket also received no scan results.
- `CAP_NET_ADMIN` covers the whole network: interfaces, routes, the firewall. It is far more than Bluetooth.

The `bluetooth` group that some systems have is not the kernel's. It is in bluetoothd's D-Bus policy, and goes with the daemon.

But the kernel checks the capability when the management socket is opened, and the socket keeps what it was given. A root process opened a socket and passed it to an ordinary user's process; that process could then change settings, scan and receive the results.

So the right to use Bluetooth is made as follows:

- A small program, `btshare-helper`, is installed setuid root and executable by one group. It opens the management socket, passes it to the program that ran it, and exits. It is no daemon and decides nothing. Who may run it may use Bluetooth, and nothing else of root's.
- The helper also loads the keys. The key files stay readable by root only, so a member of the group cannot copy the keys and pretend to be this machine to the devices it is paired with.
- The helper makes the directory in `/run` writable for its group, so that members can make their claims.
- The library runs the helper by itself when the program is not root.

A program that takes part in a pairing does see that pairing's new keys, because the kernel sends them to every management socket that may change things.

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
    peer/<name>        one socket per program that has a GATT service
    gatt-holder        claim: this program serves GATT
```

The directory is named after the adapter's address, because the kernel can give an adapter a new number after a USB reset.

### Claims

A claim is a file that a program creates with "fail if it exists" and then keeps locked (`flock`) for as long as it runs. The file contains the program's name.

- Creating the file is atomic, so two programs cannot claim the same advertising slot.
- The kernel releases the lock when the program exits, also when it crashes. A claim file whose lock is free belongs to a program that is gone. The program that notices this removes the file and what the claim stood for: the advertisement in that slot, or that scan filter.

The `pairing` claim says which program answers confirmation requests and stores the keys while a pairing is under way or a pairing window is open. Programs without the claim ignore those requests. The holder of the claim switches the adapter's "bondable" setting on, and puts it back as it was when it lets go of the claim.

### Roles: SDP server and GATT server

Two jobs can only be done by one program at a time: the SDP server on PSM 1 and the GATT server on the ATT channel. Any program that publishes an SDP record or a GATT service is able to do the job, because the code for it is in the library. The programs decide between themselves who does it:

1. A program that publishes something tries to listen on the channel.
2. If that works, it holds the role. It serves what every program has published in `sdp/` or `gatt/`, not only its own.
3. If the channel is taken, another program holds the role. The program does nothing more, apart from trying again every second or two.
4. When the holder exits, the first program whose next attempt succeeds is the new holder.

A program that publishes nothing never tries. A client that connects out for a minute does not become the machine's GATT server.

For SDP the kernel enforces a single listener, so step 1 decides the election by itself. For the ATT channel it does not: a program that starts listening takes all new connections away from the one that was listening before. So for GATT the order is the other way round. A program first takes the `gatt-holder` claim, and only the program that has the claim listens.

### SDP

An SDP record does not change while a program runs. Each program writes its record to a file in `sdp/` and removes it before exiting. The holder serves all the files and reads the directory again for each device that asks. A program that is not root cannot listen on PSM 1; the helper opens that listener for it. The file is a claim like the others: the program keeps it locked, so a record whose owner has gone can be recognised and removed.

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

**Handles.** A device may remember the handles of a service (macOS does for a paired device). Each service gets a block of 32 handles whose place comes from the name of its file, which is the program's name and a number. So a service is at the same handles whichever program is the holder, and whatever other services exist, for as long as its program keeps its name. When the table changes, the holder tells the connected devices that asked to be told (Service Changed).

### The peer socket as a control channel

The socket in `peer/` is not only for GATT values. It is the one place where the programs on an adapter can talk to each other, so it can also carry the messages they need to work together. Of the four below, handing over the GATT holder's place is built; the other three are not:

- **Handing over a role.** A holder that is about to exit says so to the next program and passes it the listening socket and the sockets of the links that are up, together with what it knows about each link (its MTU, its subscriptions). A Unix socket can carry open sockets from one process to another. The devices that are connected notice nothing. The claim is let go just before the sockets are sent, and the program that receives them takes it.
- **Keys changed.** A program that stored a new key tells the others, so that each can load the list again.
- **Asking before a change that affects everyone**, such as switching the adapter off. The others can close their links first, or say that they are busy.
- **Status.** A tool can ask each program what it has claimed and published.

A program that only connects out does not need a socket. It follows the rules and takes the key lock, and that is all.

## The library's interface

This is a first proposal. A program does not deal with the rules, the claims or the roles. It links the library and uses seven calls: join and leave, add and remove, connect and disconnect, and notify. `include/btshare.h` documents them, with `bts_forget` and the two for the event loop.

```c
struct bts;        /* an adapter that this program has joined */
struct bts_item;   /* one thing that this program has added */

/* join and leave */
struct bts *bts_join(const struct bts_config *config);   /* name, adapter, events */
void        bts_leave(struct bts *b);

/* add and remove */
struct bts_item *bts_add(struct bts *b, const struct bts_spec *spec);
void             bts_remove(struct bts_item *item);

/* connect and disconnect: the target names a function that gets the socket */
int  bts_connect(struct bts *b, const struct bts_target *target);
void bts_disconnect(struct bts *b, int fd);

/* notify: a new value of a GATT characteristic, for the devices that subscribed */
int  bts_notify(struct bts_item *item, unsigned chrc, const void *data, unsigned length);

/* forget the pairing with a device */
int  bts_forget(struct bts *b, const char *address);

/* the program's event loop */
int  bts_fd(struct bts *b);
int  bts_dispatch(struct bts *b);
```

### Join and leave

`bts_join` makes the program a participant on one adapter, under a name that is unique on the machine. It refuses, before it changes anything, when bluetoothd or another program that does not share looks after the adapter. Otherwise it does the following:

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
| Scan | A filter, whether to ask devices actively, and a function to call for each device found | To listen: adds a scan filter and claims it. To ask: starts a ten-second round whenever none is running, or uses the one that is. It filters the reports itself, and gives a device to the program when it is first heard and when its data changes |
| Listener | An L2CAP PSM or an RFCOMM channel (or "pick a free one"), the security it requires, and a function to call with each new connection | Listens, and passes each accepted socket to the program. For RFCOMM it switches the adapter's "connectable" setting on. Over LE the program also adds a connectable advertisement, or no device can reach the listener |
| RFCOMM service | An RFCOMM listener with a service UUID and name | Also publishes the SDP record, and stands for the SDP server role |
| GATT service | A service UUID, up to eight characteristics, and functions for read, write and "a device subscribed" | Publishes the description, opens the peer socket, and stands for the GATT holder's place |
| Pairing window | A duration, optionally a function that decides on each device, and one that hears how it went | Takes the pairing claim, switches bondable on for that time, answers requests and stores the keys |

Whether the program is the holder of a role is not visible to it. Its read and write functions are called in the same way in both cases.

**Notices.** Each thing that is added has a state: asked for, up, or down. The library keeps it up, and tells the program of each change through a function that the program gives with the item. "Down" means that it is not there now and will be tried again: the adapter is off or gone, or it refuses. An advertisement that the adapter has no room for is down, although the kernel accepted it.

### Notify

`bts_notify` sends a new value of a GATT characteristic to the devices that subscribed to it. A program that is not the holder sends it to the holder over its peer socket.

### Connect and disconnect

`bts_connect` starts opening a channel to another device. The target names the device, the kind of channel (an L2CAP PSM, an RFCOMM channel or the GATT channel), the security wanted, and a function for the result. The library loads the keys first. The result comes later, when the program runs its event loop: the channel's socket, or a failure with its reason.

The result comes through a function, and not as a socket that is still connecting, so that the library can bring the link up first and ask again when a request was lost (rules 13 and 14). The program does not see that.

The socket is an ordinary kernel socket. The program reads, writes and polls it itself, and the library is not in the path of the data.

A target can ask for a pairing first. The library then takes the pairing claim, pairs with the device ("just works": nobody confirms a number), stores the keys and opens the channel. If the devices are paired already, the kernel says so at once. A pairing that has not ended after five seconds is cancelled and made again, up to three times (rule 14).

`bts_disconnect` closes the socket. The kernel ends the link when no program has a channel on it any more. There is no call that ends a link.

### The event loop

The library starts no threads and never blocks. `bts_fd` gives one file descriptor that the program adds to its own poll loop. When it is readable, the program calls `bts_dispatch`, and the library calls the program's functions from there.

`bts_events` holds the functions for things that no single item covers: the adapter has gone or come back, and the keys have changed.

### What the interface leaves out

- **A GATT client.** `bts_connect` gives the raw GATT channel. Discovering services and reading characteristics is a layer above. The kernel gives the GATT channel to one program per device, so two programs cannot both be GATT clients of the same device.
- **Changing settings** such as the adapter's name. These are one per adapter, and the rules say to leave them alone.
- **Pairings that a person confirms.** Every pairing is "just works".

### Leaving kinds out

A small program can build the library without the kinds of item it does not use (`BTS_NO_ADVERT`, `BTS_NO_SCAN`, `BTS_NO_LISTEN`, `BTS_NO_PAIRING`, `BTS_NO_GATT`). btclient does: it joins, scans, pairs and connects, and takes about 20 KB of the library.

## What this does not solve

- **A holder that crashes takes the live GATT sessions with it.** The ATT channel of a link belongs to the holder's process. A handover (above) avoids the loss; a crash cannot. In the tests a crash had one of two results:
  - The device had only the GATT channel open. The link went down about four seconds after the crash. The device connected again and reached the new holder.
  - The device also had another program's channel open. The link stayed up, and GATT on it stayed dead: the device's requests got no answer from the new holder, and the device could not open the GATT channel again on that link. It works again only after the link has gone down. A new holder that took over after a crash may have to disconnect such devices, which is the one exception to rule 12.
- **Accepting a pairing needs a running program.** A device can only pair with the machine while some program has a pairing window open.
- **Finding a service takes a running program too.** SDP and GATT are answered by one of the programs that have something to offer. When the last of them leaves, nothing answers.
- **A program that ignores the rules can still break the others.** The kernel does not check who a slot, a filter or a scan belongs to, and anyone who can write in the directory can publish a service.

## Where btconsole and btclient stand

**btclient** uses this library, where no bluetoothd and no `btconsole serve` has the adapter: it joins, and scans and pairs through the library. It opens the console's channel with its own sockets, which the rules allow.

**`btconsole serve`** with its own backend does not follow the rules yet. It assumes that it is the only program on the adapter:

- It removes all advertisements when it starts and always uses slot 1 (rule 9).
- It switches bondable, connectable and discoverable off when it starts (rule 3).
- It loads the keys from `/var/lib/bluetooth` without a lock (rule 6).
- It answers every confirmation request on the adapter, and refuses when its pairing mode is closed (rule 7). A pairing that another program starts on the same adapter would be refused by it.

The library treats an adapter that `btconsole serve` has as it treats bluetoothd's: a join is refused.

## Open points

Not built:

- **The other messages on the peer socket**: telling the other programs that keys changed, asking before a change that affects everyone, and status. Programs load the keys before each connection, so the first is not needed for that.
- **The GATT database hash and "robust caching".** A device that remembers handles across connections is told of a change only while it is connected.
- **GATT indications**, and long writes in parts.
- **A GATT client**, and scanning for classic Bluetooth devices.

Not tested:

- **Other kernels and adapters.** Everything is from one kernel (6.1) and one adapter.
- **Adapters without the newer advertising commands.** The library has a path for them.
- **Adapters that filter advertisements themselves.** There the kernel passes a scan's filter on to the adapter, and it is narrower than the library's: the value is looked for at the start of a field only.
- **macOS, iOS, Android and Windows as the device at the other end.** The device in the GATT and pairing tests was a test program on a second adapter; SDP was read with BlueZ's `sdptool` from another machine.
- **A holder crash with a device that has another channel open**, with the library: the kernel tests showed that GATT stays dead on such a link, and the library does not disconnect it.

To decide:

- **The shared key directory.** The library uses `/var/lib/btshare` and also reads `/var/lib/bluetooth`. The second is the obvious place for everything, but some systems start bluetoothd when they find a pairing there (the ESP32-S31 Linux image does).
- **The times.** Three seconds before a channel is asked for again, five before a pairing is. Real answers come much sooner.
- **A bluetoothd without an SDP server.** A join is refused when a program that does not share has the adapter, and that is told by its SDP server on PSM 1. A bluetoothd set to LE only may run none.
- **The helper as a setuid program.** It takes a number from its caller, and for two of its actions a device's address or the keys of a pairing; no file names. It has had no review by anyone else.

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


## How advertising was tested

A second adapter in the same machine listened, with a scan filter so that the kernel reported every advertisement and not one per address.

- two programs each added an advertisement, got slots 4 and 3, and both were heard
- a device connected through one of them: both were heard while it was connected and after it had gone
- another program removed all advertisements: both programs were told and both were heard again
- another program switched the adapter off and on: both reported "down", then "up", and were heard again
- with four programs, the fourth advertisement was reported as "down": the adapter refused it
- a fifth program was refused, with every slot claimed
- a program was killed: its advertisement stayed on air until the next program joined, and was gone after that
- after the programs had left, nothing was heard

## How scanning was tested

- one program listened for everything and one for the service of `btconsole serve`: the first reported 22 devices in six seconds, the second the four boxes that were in range
- a third program asked actively for the same service: it got the four boxes with their names, in six reports over thirteen seconds
- another program switched the adapter off and on: the scans reported "down", then "up", and went on
- the adapter's USB driver was unbound and bound: the scans reported "down" and "up", and the filter was in the kernel again with its claim
- two listening programs were killed: their filters stayed in the kernel until the next program joined, and were gone after that
- an ordinary user, through the helper, ran the active scan with the same result

## How listening and connecting were tested

The device at the other end was the `btconsole serve` on the second adapter, or a plain socket there.

- two programs listened, one of them an ordinary user, and got PSMs 0x80 and 0x81; a third was refused a number that was taken
- a device connected to both listeners and got back what it sent
- two RFCOMM listeners got channels 1 and 2 (no device connected to them: that needs a pairing)
- a listener accepted a connection after the adapter's USB driver had been unbound and bound
- with a key from a pairing in the key directory and none in the kernel, a program connected to the box's console over an encrypted L2CAP channel and over RFCOMM, and got its login prompt; an ordinary user did the same
- without the key file the connection failed, with "could not be encrypted"
- a PSM where nothing listens was reported as refused, after four seconds: the first request was lost and the second answered
- an address that is no device was reported as not answering, after thirty seconds
- two programs asked for the GATT channel to one device: the second was told that another program has it, while a third program opened the console channel on the same link
- an unencrypted channel to a plain listener: three of three connected on the second request, about four seconds each, and data went both ways

## How pairing was tested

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

## How SDP was tested

Read with BlueZ's `sdptool` from another machine.

- two programs, one an ordinary user, each offered an RFCOMM service: both records were found, with their names and channels
- the program that served was killed: within seconds the other one served, through a listener that the helper opened, and its own record was the only one left

## How GATT was tested

The device was a test program on the second adapter that speaks ATT.

- two programs, root and an ordinary user, each offered a service: the device found both over one connection
- it read the holder's own value and the other program's, wrote the other program's and read it back
- it subscribed to a counter in each and got notifications from both
- the holder left: the device stayed connected, read the other program's value on the same connection, and went on getting its notifications; it was told that the table had changed, and found one service
- a third program came: the device was told, found its service, and read its value, passed on by a holder that is an ordinary user to an owner that is root
- the holder was killed: the device's connection broke, the third program became the holder, and the device connected again and read its value

## How the helper was tested

With the helper installed setuid root for the test user's group:

- a user outside the group could not join, and was told why
- a user in the group joined, with a key loaded from a key file that the user could not read
- the user's program advertised and was heard, and came back after a device had connected
- a root program advertised beside it and was killed; the user's next join removed its claim and its advertisement
