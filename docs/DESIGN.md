# Sharing a Bluetooth adapter without a daemon

This document describes how several programs can use one Bluetooth adapter on Linux at the same time, with no bluetoothd, no D-Bus and no other program in charge, and how the btshare library does it.

The kernel does most of the work already. Two things are missing. One is a set of rules, because the kernel's interfaces let any program undo what another one did. The other is a place where the programs can see each other's claims. That place is a directory in `/run`.

The document has these parts:

- **What the kernel does.** How the kernel behaves when several programs use one adapter. Every statement there comes from a test.
- **The rules** that follow from it.
- **Who may use Bluetooth**, and how that is arranged without root.
- **Coordination through `/run`**: the claims, and the two jobs that one program does for all.
- **The library's interface**, and the modules for other languages.
- **What this does not solve**, and **limits**: what is not built, not tested, or still to decide.

A program gets all of this from the library, and does not implement the rules itself. [TESTING.md](TESTING.md) says how each part was tested.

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
| Whose a scan filter is | Each program can add its own filters (the kernel calls them advertisement monitors). Any program can remove another's. A filter outlives the program that added it. |
| Settings | Power, bondable, connectable and the rest are one set for the adapter. Any program can change them. The others are told. |
| Keys | A program cannot add one key. It can only load a whole list, which replaces what the kernel had. Loading does not disturb a link that is up. |
| Power off | Any program can switch the adapter off. The others are told. The kernel keeps the keys, and removes every advertisement. |
| Disconnect | A disconnect through the management socket closes every program's channels to that device. |
| Pairing | Every program receives the request to confirm a pairing, and the kernel accepts the answer from any of them. Every program also receives the new keys. |
| GATT server | The kernel accepts several listeners on the ATT channel. Every new connection goes to the program that started listening last, whatever address it listens on. When that one closes, connections go to the one before it. |
| Advertising after a connection | A device that connects through an advertisement ends it. The kernel does not start it again after the disconnect (it tries to start slot 0 instead), and no event reports this. The slot still exists, and adding the advertisement again starts it, also while the device is still connected. |

### A first request that is lost

This is not the kernel's way of sharing, but it was met in every test. A device can lose the first request on a new link. It happened to channel requests, to pairings and to GATT requests, in both directions between the two adapters of the test machine. The box in the tests (Linux 6.1, a USB adapter) did so nearly every time for a channel without encryption: its kernel logged "ACL packet for unknown connection handle" and never answered. The link is up then, and the program that asked waits until the kernel gives up, which takes far longer than anyone would wait. A second request on the same link is answered at once. A request for an encrypted channel was not lost, because the link is encrypted first and that takes long enough.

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
5. **Load every key in the directory, never a part.** A program that needs keys in the kernel loads all of them, because a load replaces the kernel's list. It does this before each connection, because another program may have replaced the kernel's list in the meantime. A list is one management command, which the kernel takes up to 1028 bytes of unless the socket's limit can be raised: where it cannot, the list is cut to what fits (28 long-term keys), the key directory's own devices first, because a list that is too long would be refused whole.
6. **Take the directory's lock** while loading keys and while pairing and storing a new key. Without the lock, a load that started before a pairing ended would drop the new key from the kernel.
7. **Answer only your own pairing.** The program that starts a pairing answers the confirmation request for that device and stores its keys. No program answers for a device it did not ask to pair with.
8. **If a scan is refused as busy, listen to the scan that is running.** Never stop a scan, also not your own: it ends by itself, and another program may be waiting for its results. Filter what you receive yourself, because the kernel may report everything.
9. **For an advertisement, claim a slot first** (see below), from the highest number down. Programs that do not follow these rules start at slot 1. Never use "remove all". Remove your own slot before exiting.
10. **Keep your advertisement up yourself.** Add it again when a device has connected through it, when another program removed it, when the adapter refused it and when the adapter was switched on again. The kernel's answer to adding one says only that it noted the slot; whether the adapter took it shows in the traffic between the kernel and the adapter.
11. **Claim your scan filters and remove only your own.** Remove them before exiting.
12. **Close your channels, and end a link only when nobody uses the device.** A link carries every program's channels, and a disconnect closes them all. So each use of a device is recorded (see below), and a link is ended only by the program that takes the last record away. The kernel does not always end an unused link itself: a classic link can stay up after its last channel.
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
- The helper makes an adapter's directory in `/run` writable for its group, so that members can make their claims. The directory above it, `/run/btshare`, stays root's alone. A member of the group can therefore not put another directory, or a link, in an adapter's place. The helper sets owner and mode on directories that it has opened without following a link, never by name, and its lock file is not in the adapter's directory but beside it, where only root writes. So what a member puts inside an adapter's directory cannot make the helper change a file elsewhere, and cannot keep the helper from the keys. Files in an adapter's directories are opened without following a link and without waiting, so a link or a named pipe that a member puts there is not read as root and does not make a program hang.
- The helper passes a second socket, which watches the adapter's answers to advertising commands. That is a raw HCI socket, and a raw HCI socket gets every command to the adapter, among them the ones that carry a device's keys. The helper therefore puts a filter program on it and locks it, before the socket is bound. Only the advertising commands, the answers to them and the event that an advertising set has ended come through. The program that receives the socket cannot take the filter off.
- The library runs the helper by itself when the program is not root.

A program that takes part in a pairing does see that pairing's new keys, because the kernel sends them to every management socket that may change things.

## Coordination through `/run`

The rules above need a few facts that the kernel does not keep: who owns an advertising slot, who is pairing, which services the machine offers. The programs keep these as files in one directory per adapter:

```
/run/btshare/.<adapter address>.keys.lock
                       the lock for loading and storing keys: beside the adapter's directory, where only root writes
/run/btshare/<adapter address>/
    member/<name>      claims: one per program that has joined
    pairing            claim: this program answers pairing requests now
    adv/1 ... adv/N    claims: one per advertising slot
    monitor/<handle>   claims: one per scan filter
    sdp/<name>         one SDP record per file
    gatt/<name>        the description of one program's GATT services
    peer/<name>        one socket per program that has a GATT service
    gatt-holder        claim: this program serves GATT
    use/<device>...    claims: one per use of a device by a program
    interval/<name>    claims: the LE connection interval a program wants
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

- from holder to owner: the address of the device, the operation, the handle and the data; with a subscription, how long a notification to that device may be
- from owner to holder: a notification for every subscribed device, or for one
- from owner to holder: the value or an error

The holder enforces the security that the description asks for, so the owner is not told the security of the link. It does not need to know what a characteristic means.

**A bonded device** keeps the handles it found and does not look again when it comes back. A device that wants to be told of changes subscribes to Service Changed, and the holder keeps that with the device's bond, beside its keys, together with a sum of the table as the device last saw it. When the device comes back and its link is encrypted, it is subscribed again, and it gets the indication only when the table is another one now. An indication that says nothing is not sent: Windows drops what it was doing when it gets one.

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

A program does not deal with the rules, the claims or the roles. It links the library and uses seven calls: join and leave, add and remove, connect and disconnect, and notify. `include/btshare.h` documents them, with the two for the event loop and the smaller ones: what keys a device has, forgetting a device, giving it keys that were not made in a pairing, recording the use of a device by a socket of the program's own, and the LE connection interval.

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

int  bts_notify_to(struct bts_item *item, unsigned chrc, const struct bts_peer *peer, const void *data, unsigned length);

/* a device's keys: what it has, forgetting it, and giving it keys without a pairing */
int  bts_device_keys(struct bts *b, const char *address, struct bts_device_keys *keys);
int  bts_forget(struct bts *b, const char *address);
int  bts_forget_links(struct bts *b, const char *address);   /* and end its links */
int  bts_set_keys(struct bts *b, const struct bts_peer *peer, const unsigned char *le, const unsigned char *classic, int store);

/* a socket of the program's own to a device: recorded, so that an unused link can be ended */
struct bts_use *bts_use(struct bts *b, const struct bts_peer *peer, int classic);
void            bts_unuse(struct bts_use *use);

/* the LE connection interval this program wants */
int  bts_le_interval(struct bts *b, unsigned min_ms, unsigned max_ms);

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

`bts_notify_to` sends it to one device, for a value that is that device's alone, such as a stream of data to it. `bts_notify_room` says how long a notification to that device may be; a longer one is refused. Nothing comes back about whether the device got it, so a program that sends a stream spaces its notifications itself.

### Connect and disconnect

`bts_connect` starts opening a channel to another device. The target names the device, the kind of channel (an L2CAP PSM, an RFCOMM channel or the GATT channel), the security wanted, and a function for the result. The library loads the keys first. The result comes later, when the program runs its event loop: the channel's socket, or a failure with its reason.

The result comes through a function, and not as a socket that is still connecting, so that the library can bring the link up first and ask again when a request was lost (rules 13 and 14). The program does not see that.

The socket is an ordinary kernel socket. The program reads, writes and polls it itself, and the library is not in the path of the data.

A target can ask for a pairing first. The library then takes the pairing claim, pairs with the device ("just works": nobody confirms a number), stores the keys and opens the channel. If the devices are paired already, the kernel says so at once. A pairing that has not ended after five seconds is cancelled and made again, up to three times (rule 14).

`bts_disconnect` closes the socket, and ends the device's link when nobody uses the device any more.

A program may also close the socket itself. Many languages do: a Go file, a Python socket that is dropped and a Rust descriptor all close with `close()`, and nothing tells the library. So the library looks. With each channel it records which socket the descriptor was, and from `bts_dispatch`, at least every two seconds while it has handed out a channel, it checks that each descriptor is still open and still that socket. One that is not was closed, and its record ends as `bts_disconnect` would have ended it. The number alone would not do, because the kernel gives a closed descriptor's number to the next thing that is opened. The cost is one timer every two seconds while a channel is open. The limit is a program that copies the descriptor and closes the one it was given: for the library that channel is closed, and such a program records its use itself with `bts_use`.

### Who uses a device

Whether a link can be ended is a question no program can answer alone: it does not see the others' channels. So each use of a device is a claim in `use/`, named after the device, the kind of link and the program. The library makes one for every channel it hands out, and takes it back in `bts_disconnect`. The holder of the GATT server makes one for a device while it has subscribed to any program's service. A program that opens a socket of its own, such as a classic L2CAP channel, which the library has no listener for, calls `bts_use` before it opens the socket and `bts_unuse` after it has closed it.

Taking a use back with `bts_unuse` ends the device's link on that kind of link when no other use is recorded. `bts_drop_use` takes it back and leaves the link, for a link that has gone by itself or that the program wants to stay. A use that is never taken back keeps the link up, and ends with its program. The record is made before the socket is opened, so that a program that is about to connect is seen by one that is about to end the link.

A program with an RFCOMM listener of its own still wants other devices to find its service. A record item (`BTS_RECORD`) publishes the service's record, with the channel and a name, in the SDP server that the programs share, and makes the adapter connectable, as a listener of the library's does.

### The LE connection interval

The interval of LE connections is one setting for the adapter. A program states the interval it wants with `bts_le_interval`, which is a claim in `interval/`. The library gives the adapter the shortest that any program wants, and the next one when that program leaves; when none is left, the kernel's own. After a program that had a wish was killed, the next program to join puts it right.

### Keys and pairing

`bts_device_keys` says what keys a device has, for classic Bluetooth and for LE: whether there is one, whether a person confirmed the pairing, whether it was made with Secure Connections, and its size. It comes from the key files, through the helper for a program that is not root.

A pairing window can be discoverable, so that classic devices find the adapter while it is open. It can also be asked before a new key is stored (`store`), and is told what the pairing made a key for and what the device had before. The kernel completes some pairings without asking anybody, so this is the one place where a program can refuse a new key for a device that had one already. A refused key is taken out of the kernel, its link is ended, and the stored keys are loaded again.

A key file has the keys of both kinds of link. Storing a pairing replaces the keys of the kind it was over and keeps the other's.

`bts_forget` removes a device's keys from the kernel and from the files: its file in the key directory, and the key groups in its file under `/var/lib/bluetooth`, from where they would be loaded again. The rest of that file is bluetoothd's and stays. `bts_forget_links` also ends the device's links.

`bts_set_keys` gives a device keys that both sides got in another way than by pairing. The kernel gets them as authenticated keys of Secure Connections, and they take the place of all keys that the device had. They are stored, or hold for as long as the program runs.

A key that isn't stored still has to be where every program finds it, because each load of the keys replaces the kernel's whole list. It is a claim in `/run/btshare/.<adapter>.keys/`, which only root can read, and every load takes these before the key files. The key of a program that was killed is left out at the next load. It is in the kernel until then.

The call needs a program that runs as root. The helper doesn't do it, because a member of the group could then give a device a key of their own choice.

### The event loop

The library starts no threads and does not block for long. `bts_fd` gives one file descriptor that the program adds to its own poll loop. When it is readable, the program calls `bts_dispatch`, and the library calls the program's functions from there.

`bts_events` holds the function for what no single item covers: the adapter has gone or come back, or was switched off or on.

### A GATT client

`bts_gatt_connect` connects to another device's GATT server. It is a connection like any other, over the GATT channel, with the same options: encryption, and a pairing first. When the channel is open the library asks the device what it has: its services, their characteristics, and the descriptors of each. Then it gives the program the client, with that table.

`bts_gattc_read`, `bts_gattc_write` and `bts_gattc_subscribe` take a characteristic's handle. The protocol allows one request at a time, so the library queues them and answers each through the function given with it. A value that does not fit in one answer is read in parts, and one that does not fit in one packet is written in parts, each up to 512 bytes. A descriptor is read and written by its handle in the same way. Notifications go to the function named at the connection.

The kernel gives the GATT channel to one program for each device, so two programs cannot both be GATT clients of the same device. The second is told so.

On top of this, the Python module has a backend for bleak, the library that most Python programs for Bluetooth devices use. A program that uses bleak can name this backend and then runs without bluetoothd.

### What the interface leaves out


- **Changing settings** such as the adapter's name. These are one per adapter, and the rules say to leave them alone.
- **Pairings that a person confirms.** Every pairing is "just works".

### Leaving kinds out

A small program can build the library without the kinds of item it does not use (`BTS_NO_ADVERT`, `BTS_NO_SCAN`, `BTS_NO_LISTEN`, `BTS_NO_PAIRING`, `BTS_NO_GATT`). btclient does: it joins, scans, pairs and connects, and takes about 20 KB of the library.

## Other languages

`make` also builds a shared library, `libbtshare.so.0`. It exports the calls of `btshare.h` and nothing else. `bts_abi()` gives the version of the interface, which is also the number in the library's name. It goes up when a structure or a call changes so that an older program would no longer fit.

There are modules for five languages in `bindings/`. Each has the same calls as the C interface, in the way of its language, and a README.

| Language | How it gets the library | A channel is |
|---|---|---|
| Python | It loads the shared library. Nothing is compiled. It also has a backend for bleak. | a Python socket |
| Lua 5.4 | A C module that holds the library. | a file descriptor, with `read`, `write` and `close` |
| Go | The C sources are compiled in through cgo. | an `*os.File` |
| Rust | The crate's build compiles the C sources in. | an `OwnedFd` |
| Node.js | A native addon that holds the library, watched in Node's own event loop. | a `Channel` that emits `'data'` |
| MicroPython | A C module that is built into MicroPython, with the library linked in. | a file descriptor, with the module's `read` and `write` |

A module describes the header's structures in its own way. `tests/abi.c` prints their layout as the C compiler has it, and the Python and Rust tests compare their description with that. A change in `btshare.h` that a module does not follow fails its test.

None of the modules is published to a package registry. They are used from a checkout of the repository.

## What this does not solve

- **A holder that crashes takes the live GATT sessions with it.** The ATT channel of a link belongs to the holder's process. A handover (above) avoids the loss; a crash cannot. In the tests a crash had one of two results:
  - The device had only the GATT channel open. The link went down about four seconds after the crash. The device connected again and reached the new holder.
  - The device also had another program's channel open. The link stayed up, and GATT on it stayed dead: the device's requests got no answer from the new holder, and the device could not open the GATT channel again on that link. It works again only after the link has gone down. A new holder that took over after a crash may have to disconnect such devices, which is the one exception to rule 12.
- **Accepting a pairing needs a running program.** A device can only pair with the machine while some program has a pairing window open.
- **Finding a service takes a running program too.** SDP and GATT are answered by one of the programs that have something to offer. When the last of them leaves, nothing answers.
- **A program that ignores the rules can still break the others.** The kernel does not check who a slot, a filter or a scan belongs to, and anyone who can write in the directory can publish a service.

## Programs that use the library

**btclient** uses this library, where no bluetoothd and no `btconsole serve` has the adapter: it joins, and scans and pairs through the library. It opens the console's channel with its own sockets, which the rules allow.

**`btconsole serve`** with its own backend does not follow the rules yet. It assumes that it is the only program on the adapter:

- It removes all advertisements when it starts and always uses slot 1 (rule 9).
- It switches bondable, connectable and discoverable off when it starts (rule 3).
- It loads the keys from `/var/lib/bluetooth` without a lock (rule 6).
- It answers every confirmation request on the adapter, and refuses when its pairing mode is closed (rule 7). A pairing that another program starts on the same adapter would be refused by it.

The library treats an adapter that `btconsole serve` has as it treats bluetoothd's: a join is refused.

## Limits

Not built:

- **The other messages on the peer socket**: telling the other programs that keys changed, asking before a change that affects everyone, and status. Programs load the keys before each connection, so the first is not needed for that.
- **The GATT database hash and "robust caching".** A bonded device that subscribed to Service Changed is told of a change when it comes back; one that relies on the hash is not.
- **GATT indications** from the library's own server: a characteristic that indicates is served as one that notifies.
- **Scanning for classic Bluetooth devices.**

Not tested:

- **Other kernels and adapters.** Everything is from one kernel (6.1) and one adapter.
- **Adapters without the newer advertising commands.** The library has a path for them.
- **Adapters that filter advertisements themselves.** There the kernel passes a scan's filter on to the adapter, and it is narrower than the library's: the value is looked for at the start of a field only.
- **macOS, iOS, Android and Windows as the device at the other end.** The device in the GATT and pairing tests was a test program on a second adapter; SDP was read with BlueZ's `sdptool` from another machine.
- **A holder crash with a device that has another channel open**, with the library: the kernel tests showed that GATT stays dead on such a link, and the library does not disconnect it.
- **From the modules for other languages**: a pairing window, RFCOMM, and a normal user through the helper. The C library does these and is tested for them.

To decide:

- **The shared key directory.** The library uses `/var/lib/btshare` and also reads `/var/lib/bluetooth`. The second is the obvious place for everything, but some systems start bluetoothd when they find a pairing there (the ESP32-S31 Linux image does).
- **The times.** Three seconds before a channel is asked for again, five before a pairing is. Real answers come much sooner.
- **A bluetoothd without an SDP server.** A join is refused when a program that does not share has the adapter, and that is told by its SDP server on PSM 1. A bluetoothd set to LE only may run none.
- **The helper as a setuid program.** It takes a number from its caller, and for some of its actions a device's address, the keys of a pairing or a number to keep; no file names. It answers what keys a device has with the facts, never with a key. It has had one automated review and none by a person. That review found that a member of the group could make the helper change the owner and mode of any file, through a link in `/run/btshare`, and could read keys from the socket that watches advertising. Both are closed, as described under the right to use Bluetooth above. A review by a person is still wanted.
- **Publishing the modules** to PyPI, crates.io, npm and the Go module proxy.
