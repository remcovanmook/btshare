/* SPDX-License-Identifier: BSD-2-Clause */
/*
 * btshare: several programs on one Bluetooth adapter, with no daemon in charge.
 *
 * A program joins an adapter, adds what it offers, connects to other devices, and leaves. The
 * library follows the rules that make this safe next to other programs that use it
 * (docs/DESIGN.md).
 *
 * The library starts no threads and does not block for long. bts_fd() is a file descriptor for
 * the program's own poll loop; when it is readable the program calls bts_dispatch(), and the
 * functions in struct bts_events are called from there.
 */
#ifndef BTSHARE_H
#define BTSHARE_H

#ifdef __cplusplus
extern "C" {
#endif

/* The calls that a shared library exports: everything else in it stays inside. */
#if defined(__GNUC__) || defined(__clang__)
#define BTS_API __attribute__((visibility("default")))
#else
#define BTS_API
#endif

/*
 * The version of the interface, for programs that load the library at run time: it goes up when
 * a structure or a call changes so that an older program would no longer fit. The shared
 * library's name carries the same number (libbtshare.so.0).
 */
#define BTS_ABI 0
BTS_API int bts_abi(void);

struct bts;	/* an adapter that this program has joined */
struct bts_item;	/* one thing that this program has added */

enum bts_adapter_state {
	BTS_ADAPTER_GONE,	/* unplugged, or its driver has gone */
	BTS_ADAPTER_BACK,	/* there again, perhaps under another hciN: set up as at the join */
	BTS_ADAPTER_OFF,	/* switched off by somebody: links are down; the kernel keeps the keys */
	BTS_ADAPTER_ON,		/* switched on again by somebody */
};

struct bts_peer;

struct bts_events {
	void (*adapter)(struct bts *b, enum bts_adapter_state state, void *user);
	/* A device has connected to the adapter, or has gone (UP 0): any device, on any program's doing. */
	void (*link)(struct bts *b, const struct bts_peer *peer, int up, void *user);
};

struct bts_config {
	const char *name;		/* this program, unique on the machine: [A-Za-z0-9_-], 1-32 */
	const char *adapter;		/* "hci0", "AA:BB:CC:DD:EE:FF", or NULL: the first one */
	const struct bts_events *events;	/* or NULL */
	void *user;			/* passed to the events */
	const char *run_dir;		/* NULL: /run/btshare */
	const char *key_dir;		/* NULL: /var/lib/btshare */
};

/*
 * Join the adapter. The adapter is switched on, with LE, simple pairing and Secure Connections
 * where it has them and they were off; every stored key is loaded into the kernel; what programs
 * that have gone left behind is cleaned up.
 *
 * NULL on failure, with errno set, and bts_why() says what happened:
 *   ENODEV  no such adapter
 *   EBUSY   another program has the adapter to itself (an HCI user channel)
 *   EADDRINUSE  bluetoothd, or another program that does not share, looks after the adapter
 *           (it runs an SDP server): nothing was changed
 *   EEXIST  a program of this name has joined already
 *   EPERM   not allowed: the program is not root, and may not run btshare-helper
 *   EINVAL  the name
 */
BTS_API struct bts *bts_join(const struct bts_config *config);

/* Leave: what this program added is taken away. The adapter stays as it is, for the others. */
BTS_API void bts_leave(struct bts *b);

BTS_API int bts_fd(struct bts *b);
BTS_API int bts_dispatch(struct bts *b);	/* 0, or -1: the management socket has failed */

/*
 * Add and remove.
 *
 * bts_add() publishes one thing and returns its item, or NULL with errno and bts_why():
 *   ENOSPC  every advertising slot of the adapter is taken
 *   EMSGSIZE the data is too long
 *   ENODEV  the adapter has gone
 * An item starts as BTS_ITEM_PENDING. The library keeps it up from then on: it adds an
 * advertisement again when the adapter stopped it (a device that connects ends a connectable
 * advertisement), when the adapter refused it, and when the adapter comes back. Each change of
 * state is told to the item's notice function, from bts_dispatch().
 *
 * bts_remove() takes the item away. bts_leave() removes the items that are left.
 */
enum bts_kind {
	BTS_ADVERT = 1,
	BTS_SCAN,
	BTS_LISTEN,
	BTS_PAIRING,
	BTS_GATT_SERVICE,
	BTS_RECORD,
};

enum bts_item_state {
	BTS_ITEM_PENDING,	/* asked for; the adapter has not answered yet */
	BTS_ITEM_UP,
	BTS_ITEM_DOWN,		/* not there now (the adapter is off or gone, or refuses): tried again later */
};

/*
 * An advertisement. DATA and SCAN_RSP are in the format that goes on air: one or more of length,
 * type, value. At most 31 bytes each; 28 for DATA when DISCOVERABLE, which adds the flags field.
 * MIN_MS and MAX_MS give the interval; 0 for the kernel's (1.28 s).
 */
struct bts_advert {
	const void *data;
	unsigned data_len;
	const void *scan_rsp;
	unsigned scan_rsp_len;
	int connectable;
	int discoverable;
	unsigned min_ms, max_ms;
};

/*
 * A scan: the devices that advertise nearby, each given to FOUND from bts_dispatch().
 *
 * Without ACTIVE the adapter only listens, for as long as the item exists. That costs the other
 * devices nothing, and it does not get what a device sends only when asked: often its name.
 * With ACTIVE the adapter asks each device, in rounds of about ten seconds that follow each
 * other. Every program's scan uses the same rounds, and every program is given the results.
 *
 * The filter: only advertisements that have a field of type AD_TYPE with VALUE somewhere in it.
 * VALUE_LEN 0: every advertisement. (The kernel does not filter: the library does.)
 *
 * A device is reported when it is first heard and when its data changes, and again every
 * REPEAT_MS if that is not 0. The library remembers the last 32 devices of a scan.
 */
struct bts_found {
	const char *address;	/* "AA:BB:CC:DD:EE:FF" */
	int random;		/* a random address, not a public one: needed to connect */
	int rssi;		/* dBm; 127: not known */
	int connectable;
	const unsigned char *data;	/* as it was on air: one or more of length, type, value */
	unsigned data_len;
};

struct bts_scan {
	int active;
	unsigned char ad_type;
	const void *value;
	unsigned value_len;	/* at most 31 */
	unsigned repeat_ms;
	void (*found)(struct bts_item *item, const struct bts_found *device, void *user);
};

/*
 * Channels: what data goes over. A channel is an ordinary kernel socket, and the program reads
 * and writes it itself.
 */
enum bts_transport {
	BTS_L2CAP = 1,	/* an L2CAP channel over LE, by its PSM: 0x80 to 0xff are free to use */
	BTS_RFCOMM,	/* an RFCOMM channel over classic Bluetooth, 1 to 30 */
	BTS_GATT,	/* the GATT channel of an LE link: for bts_connect() only, one program per device */
};

enum bts_security {
	BTS_SEC_NONE,		/* no encryption asked for */
	BTS_SEC_ENCRYPTED,	/* encrypted: the devices must be paired */
	BTS_SEC_AUTHENTICATED,	/* and the pairing must have been confirmed by a person */
};

/*
 * A listener. NUMBER is the PSM or the RFCOMM channel, or 0 for one that is free:
 * bts_number() says which it became. The kernel lets only one program listen on a number.
 * ACCEPTED is called from bts_dispatch() with each new connection's socket, which is the
 * program's from then on, to close when done. The socket does not block, as a connection's.
 *
 * Other devices can reach a listener only when the adapter lets them connect: over LE that takes
 * a connectable advertisement (BTS_ADVERT); for RFCOMM the library switches the adapter's
 * "connectable" setting on.
 *
 * An RFCOMM listener with a SERVICE_UUID is a service that other devices can find: the library
 * publishes its SDP record, with the channel and SERVICE_NAME, and takes it away with the item.
 * The UUID is 2 or 16 bytes, as it is written (the Serial Port's is 0x11, 0x01).
 */
struct bts_peer {
	const char *address;	/* "AA:BB:CC:DD:EE:FF" */
	int random;
};

struct bts_listen {
	enum bts_transport transport;
	unsigned number;
	enum bts_security security;
	void (*accepted)(struct bts_item *item, int fd, const struct bts_peer *peer, void *user);
	const unsigned char *service_uuid;	/* or NULL */
	unsigned service_uuid_len;
	const char *service_name;
};

/*
 * A pairing window: while it is there, other devices can pair with this machine.
 *
 * Only one program at a time can have one, or be pairing: bts_add() fails with EBUSY otherwise.
 * The window closes after SECONDS (0: when the item is removed), and the item is down then.
 * ALLOW, if given, is asked about each device that wants to pair, and answers 1 or 0; without it
 * every device is let in. PAIRED tells how it went. The pairing is "just works": nobody confirms
 * a number. The keys are stored by the library.
 *
 * For a device to pair over LE the adapter must be reachable: add a connectable advertisement.
 */
struct bts_key {
	int present;
	int authenticated;	/* a person confirmed the pairing */
	int secure_connections;
	unsigned size;		/* the key's, in bytes: 7 to 16 */
};
struct bts_device_keys {
	struct bts_key classic, le;
};
/* A key that a pairing has made, before it is stored. */
struct bts_new_key {
	const char *address;
	int random;
	int classic, le;		/* what the pairing made a key for: one, or both when one key came from the other */
	struct bts_device_keys had;	/* what the device had before */
};
/*
 * More of a window:
 *
 * DISCOVERABLE: the adapter can be found by classic devices that search, for as long as the
 * window is open. It is put back as it was afterwards.
 *
 * STORE, if given, is asked before the key of a pairing is stored, and answers 1 or 0. It is asked
 * once for a device while its link is up: the keys of one pairing come one after another, and
 * its answer holds for all of them. On 0 the
 * key is not stored, the device's link is ended, and the kernel gets back the keys that the
 * device had. The kernel does not
 * ask before every pairing (a classic "just works" one goes by ALLOW unseen), so this is where a
 * program can refuse a new key for a device that had one already.
 *
 * PAIRED is called for each pairing that was stored, also a device's second, and with OK 0 for
 * one that failed or was refused.
 */
struct bts_pairing {
	unsigned seconds;
	int (*allow)(struct bts_item *item, const struct bts_peer *peer, void *user);
	void (*paired)(struct bts_item *item, const struct bts_peer *peer, int ok, void *user);
	int discoverable;
	int (*store)(struct bts_item *item, const struct bts_new_key *key, void *user);
};

/*
 * A GATT service: characteristics that other devices read, write and subscribe to over LE.
 *
 * One program on the adapter serves GATT for all of them (the kernel has one GATT channel for
 * each link). Which program that is, is settled between the programs and is not visible here:
 * READ, WRITE and SUBSCRIBED are called from bts_dispatch() in the same way either way.
 *
 * READ fills OUT (at most 512 bytes) and returns the length, or -1 to refuse. WRITE returns 0,
 * or -1 to refuse. SUBSCRIBED tells that a device wants, or no longer wants, the notifications
 * of a characteristic. bts_notify() sends a new value to the devices that want it.
 *
 * At most 8 characteristics. UUIDs are 2 or 16 bytes, as they are written. GATT is for small
 * values that are looked up; for a stream of data, tell the device a PSM in a characteristic and
 * use a listener.
 */
enum {
	BTS_CHRC_READ = 0x02,
	BTS_CHRC_WRITE_NO_ANSWER = 0x04,
	BTS_CHRC_WRITE = 0x08,
	BTS_CHRC_NOTIFY = 0x10,
};

struct bts_chrc {
	const unsigned char *uuid;
	unsigned uuid_len;
	unsigned properties;	/* BTS_CHRC_* */
	int encrypted;		/* only over an encrypted link */
};

struct bts_gatt {
	const unsigned char *uuid;
	unsigned uuid_len;
	const struct bts_chrc *chrcs;
	unsigned n_chrcs;
	int (*read)(struct bts_item *item, unsigned chrc, const struct bts_peer *peer, unsigned char *out, void *user);
	int (*write)(struct bts_item *item, unsigned chrc, const struct bts_peer *peer, const unsigned char *data, unsigned len, void *user);
	void (*subscribed)(struct bts_item *item, unsigned chrc, const struct bts_peer *peer, int on, void *user);
};

/*
 * A record of an RFCOMM service that the program listens for with a socket of its own: other
 * devices find the service, with CHANNEL and SERVICE_NAME, as they find a listener's. The adapter
 * is made to answer when it is called ("connectable"), as for an RFCOMM listener. A program has
 * a socket of its own when it has to hold on to its connections in a way a listener's function
 * does not allow; it records what it uses with bts_use().
 */
struct bts_record {
	unsigned channel;
	const unsigned char *service_uuid;	/* 2 or 16 bytes, as it is written */
	unsigned service_uuid_len;
	const char *service_name;
};

struct bts_spec {
	enum bts_kind kind;
	union {
		struct bts_advert advert;
		struct bts_scan scan;
		struct bts_listen listen;
		struct bts_pairing pairing;
		struct bts_gatt gatt;
		struct bts_record record;
	};
	void (*notice)(struct bts_item *item, enum bts_item_state state, void *user);	/* or NULL */
	void *user;
};

BTS_API struct bts_item *bts_add(struct bts *b, const struct bts_spec *spec);
BTS_API void bts_remove(struct bts_item *item);
BTS_API enum bts_item_state bts_state(const struct bts_item *item);
BTS_API unsigned bts_number(const struct bts_item *item);	/* a listener's PSM or channel */
/*
 * The handle that devices see for the value of characteristic CHRC of a GATT service. It follows
 * from the program's name, so it is the same on every run; when two services on the adapter fall
 * on the same place, the one read second is moved, and this is then not where it is.
 */
BTS_API unsigned bts_gatt_handle(const struct bts_item *item, unsigned chrc);

/* Notify: a new value of characteristic CHRC of a GATT service, to the devices that subscribed. 0, or -1. */
BTS_API int bts_notify(struct bts_item *item, unsigned chrc, const void *data, unsigned len);
/*
 * The same to one device, for a value that is that device's alone (a stream of data to it). It
 * fails when the device has not subscribed, and with EMSGSIZE when the value is longer than one
 * notification to that device holds: bts_notify_room() says how long that is, from the moment
 * SUBSCRIBED is called for the device (0: it has not subscribed). Nothing says whether the device
 * got it: a program that sends a stream spaces its notifications itself.
 */
BTS_API int bts_notify_to(struct bts_item *item, unsigned chrc, const struct bts_peer *peer, const void *data, unsigned len);
BTS_API unsigned bts_notify_room(const struct bts_item *item, unsigned chrc, const struct bts_peer *peer);

/*
 * Connect and disconnect.
 *
 * bts_connect() starts opening a channel to another device. The stored keys are loaded into the
 * kernel first. It returns 0 when the attempt has started, or -1 with errno and bts_why().
 *
 * The result comes later, from bts_dispatch(), to DONE: the channel's socket, or -1 with errno
 * and bts_why(). When a pairing was asked for and it failed, errno is EACCES (the device did not
 * let us pair) or EHOSTUNREACH (it did not answer); any other failure is the channel's, with the
 * devices paired. The socket is an ordinary kernel socket and the program's from then on. It does
 * not block. Just after it has opened, a write can fail with EAGAIN although poll() says the
 * socket is writable: the other side has not yet said how much it will take. An LE connection
 * can take several seconds; an attempt is given up after 30.
 *
 * A device can lose the first request on a new link (Linux with a USB adapter does, now and
 * then). The link is up then and no answer ever comes. The library asks again when a link has
 * been up for three seconds without an answer, so the program does not have to.
 *
 * bts_disconnect() closes the socket. The kernel ends the link to the device when no program
 * has a channel on it any more. There is no call that ends a link. A plain close() of the socket
 * does the same, a little later: see "Links" below.
 */
struct bts_target {
	const char *address;
	int random;		/* an LE random address: a scan says so (struct bts_found) */
	enum bts_transport transport;
	unsigned number;	/* the PSM or the RFCOMM channel; not used for BTS_GATT */
	enum bts_security security;
	int pair;		/* pair with the device first, if it is not paired yet: it must let us */
	void (*done)(struct bts *b, int fd, void *user);
	void *user;
};

BTS_API int bts_connect(struct bts *b, const struct bts_target *target);

/*
 * A GATT client: the services of another device.
 *
 * bts_gatt_connect() connects to a device's GATT server and finds out what it has. The result
 * comes from bts_dispatch(), to CONNECTED: the client, or NULL with errno and bts_why(). The
 * kernel lets one program at a time be the GATT client of a device: a second one gets EBUSY.
 *
 * bts_gattc_table() gives what was found: every characteristic, with the service it is in. A
 * characteristic is named by its handle in the calls below.
 *
 * A read or a write is asked for, and answered later, from bts_dispatch(), through the function
 * given with it: STATUS is 0, or the device's error code (an ATT error, such as 0x05 for
 * "insufficient authentication"), or -1 when the connection has gone. A value that does not fit
 * in one answer is read in parts, up to 512 bytes, and a write WITH_ANSWER that does not fit in
 * one packet is sent in parts, up to 512 bytes. A write WITH_ANSWER 0 is sent and not answered,
 * and has to fit in a packet.
 *
 * bts_gattc_subscribe() asks for a characteristic's notifications, which go to NOTIFIED.
 *
 * DISCONNECTED tells that the connection has gone. The client is not to be used after that
 * function returns, nor after bts_gattc_close(), which ends it from this side.
 */
struct bts_gattc;

struct bts_gattc_chrc {
	unsigned handle;		/* of its value: what read, write and subscribe take */
	unsigned properties;		/* BTS_CHRC_*, as the device says */
	unsigned char uuid[16];		/* as it is written; UUID_LEN is 2 or 16 */
	unsigned uuid_len;
	unsigned char service[16];	/* the service it is in */
	unsigned service_len;
	unsigned service_handle;
};

struct bts_gatt_target {
	const char *address;
	int random;
	enum bts_security security;
	int pair;		/* pair first, if the devices are not paired */
	void (*connected)(struct bts *b, struct bts_gattc *g, void *user);
	void (*disconnected)(struct bts_gattc *g, void *user);	/* or NULL */
	void (*notified)(struct bts_gattc *g, unsigned handle, const unsigned char *data, unsigned len, void *user);	/* or NULL */
	void *user;
};

BTS_API int bts_gatt_connect(struct bts *b, const struct bts_gatt_target *target);
BTS_API unsigned bts_gattc_table(const struct bts_gattc *g, const struct bts_gattc_chrc **chrcs);	/* how many */
/*
 * The descriptors that the device's characteristics have: what says more about a characteristic,
 * such as its description for people or its format. A descriptor is read and written by its
 * handle, as a characteristic's value is. The one a device subscribes with is among them, and
 * bts_gattc_subscribe() writes it.
 */
struct bts_gattc_desc {
	unsigned handle;
	unsigned characteristic;	/* the handle of the characteristic it belongs to */
	unsigned char uuid[16];		/* as it is written; UUID_LEN is 2 or 16 */
	unsigned uuid_len;
};
BTS_API unsigned bts_gattc_descriptors(const struct bts_gattc *g, const struct bts_gattc_desc **descs);	/* how many */
BTS_API unsigned bts_gattc_mtu(const struct bts_gattc *g);
BTS_API int bts_gattc_read(struct bts_gattc *g, unsigned handle,
			   void (*done)(struct bts_gattc *g, int status, const unsigned char *data, unsigned len, void *user), void *user);
BTS_API int bts_gattc_write(struct bts_gattc *g, unsigned handle, const void *data, unsigned len, int with_answer,
			    void (*done)(struct bts_gattc *g, int status, void *user), void *user);
BTS_API int bts_gattc_subscribe(struct bts_gattc *g, unsigned handle, int on,
				void (*done)(struct bts_gattc *g, int status, void *user), void *user);
BTS_API void bts_gattc_close(struct bts_gattc *g);

/*
 * Forget the pairing with a device: its keys go from the kernel and from the key directory.
 * 0, or -1 with errno and bts_why().
 */
BTS_API int bts_forget(struct bts *b, const char *address);
/* The same, and the device's links are ended: for a device that is to be kept out from now. */
BTS_API int bts_forget_links(struct bts *b, const char *address);
/*
 * Give a device keys that both sides got in another way than by pairing. They are loaded as those
 * of a pairing are, as authenticated keys of Secure Connections, and they take the place of
 * all keys that the device had, of either kind. LE and CLASSIC: 16 bytes each, in the order bluetoothd's files have
 * them, or NULL for none of that kind. PEER is the device's own address: public, or a static
 * random one (LE only).
 *
 * STORE 0: until this program ends, and whatever other program loads the keys meanwhile. The
 * device's stored keys come back after it. Both NULL takes such keys back sooner; a link that is
 * up stays up. STORE 1: in the key directory. bts_forget() removes either.
 *
 * This needs root itself, not the helper: whoever may run that may use Bluetooth, but may not
 * decide what key a device has. 0, or -1 with errno and bts_why(): EPERM, EINVAL, and EBUSY when
 * another program has given this device a key.
 */
BTS_API int bts_set_keys(struct bts *b, const struct bts_peer *peer, const unsigned char *le, const unsigned char *classic, int store);
/*
 * What keys a device has, for classic Bluetooth and for LE: from the key files, which a program
 * need not be able to read itself. 0, or -1 with bts_why().
 */
BTS_API int bts_device_keys(struct bts *b, const char *address, struct bts_device_keys *keys);
BTS_API void bts_disconnect(struct bts *b, int fd);
/*
 * Links, when a program has sockets of its own.
 *
 * A link to a device is shared by every program that has a channel on it, and no program can
 * see another's channels. So that a link nobody uses any more can be ended, each use of a device
 * is recorded. btshare records the channels it hands out, from the moment it does until
 * bts_disconnect(). A channel that the program closes itself, with close(), is noticed: within
 * two seconds, from bts_dispatch(), the library does what bts_disconnect() would have done. It
 * goes by the descriptor it handed out. A program that makes a copy of it (dup(), or a child
 * that inherits it) and closes the one it was given has no channel as far as the library knows:
 * it records the use itself, with bts_use(). A program that opens a socket of its own (a classic L2CAP channel, say)
 * records it itself: bts_use() before it opens the socket, which it binds to bts_adapter() as
 * for any socket to a device on this adapter, and bts_unuse() after it has closed it.
 *
 * bts_unuse() and bts_disconnect() end the device's link when no use of it is recorded any more,
 * by this program or another. A use that is never taken back keeps the link: it ends with its
 * program. CLASSIC: the link of classic Bluetooth, and not the LE one.
 */
struct bts_use;
BTS_API struct bts_use *bts_use(struct bts *b, const struct bts_peer *peer, int classic);
BTS_API void bts_unuse(struct bts_use *use);
/* Take a use back and leave the link as it is: for a link that has gone by itself, or that the program does not want ended. */
BTS_API void bts_drop_use(struct bts_use *use);
/*
 * The interval of LE connections, which is one setting for the adapter: the time between two
 * moments at which the devices can exchange data. A program says what it wants, in milliseconds
 * (7.5 to 4000; the kernel's own is 30 to 50), and the adapter gets the shortest that any of its
 * programs wants. 0 and 0: this program has no wish any more. It holds for connections made
 * from then on. 0, or -1 with bts_why().
 */
BTS_API int bts_le_interval(struct bts *b, unsigned min_ms, unsigned max_ms);

/* The adapter: its address ("AA:BB:CC:DD:EE:FF"), its number N in hciN now (-1 while gone). */
BTS_API const char *bts_adapter(const struct bts *b);
BTS_API int bts_index(const struct bts *b);
/* How many devices had keys at the last load. */
BTS_API int bts_keys(const struct bts *b);

/* The last failure in this thread, in words. */
BTS_API const char *bts_why(void);

#ifdef __cplusplus
}
#endif

#endif
