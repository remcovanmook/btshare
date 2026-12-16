/* SPDX-License-Identifier: BSD-2-Clause */
/*
 * btshare: several programs on one Bluetooth adapter, with no daemon in charge.
 *
 * A program joins an adapter, adds what it offers, connects to other devices, and leaves. The
 * library follows the rules that make this safe next to other programs that use it
 * (docs/DESIGN.md). So far there are join and leave, and add and remove for advertisements and scans.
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

struct bts;	/* an adapter that this program has joined */
struct bts_item;	/* one thing that this program has added */

enum bts_adapter_state {
	BTS_ADAPTER_GONE,	/* unplugged, or its driver has gone */
	BTS_ADAPTER_BACK,	/* there again, perhaps under another hciN: set up as at the join */
	BTS_ADAPTER_OFF,	/* switched off by somebody: links are down; the kernel keeps the keys */
	BTS_ADAPTER_ON,		/* switched on again by somebody */
};

struct bts_events {
	void (*adapter)(struct bts *b, enum bts_adapter_state state, void *user);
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
 *   EEXIST  a program of this name has joined already
 *   EPERM   not allowed: the program is not root, and may not run btshare-helper
 *   EINVAL  the name
 */
struct bts *bts_join(const struct bts_config *config);

/* Leave: what this program added is taken away. The adapter stays as it is, for the others. */
void bts_leave(struct bts *b);

int bts_fd(struct bts *b);
int bts_dispatch(struct bts *b);	/* 0, or -1: the management socket has failed */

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

struct bts_spec {
	enum bts_kind kind;
	union {
		struct bts_advert advert;
		struct bts_scan scan;
	};
	void (*notice)(struct bts_item *item, enum bts_item_state state, void *user);	/* or NULL */
	void *user;
};

struct bts_item *bts_add(struct bts *b, const struct bts_spec *spec);
void bts_remove(struct bts_item *item);
enum bts_item_state bts_state(const struct bts_item *item);

/* The adapter: its address ("AA:BB:CC:DD:EE:FF"), its number N in hciN now (-1 while gone). */
const char *bts_adapter(const struct bts *b);
int bts_index(const struct bts *b);
/* How many devices had keys at the last load. */
int bts_keys(const struct bts *b);

/* The last failure in this thread, in words. */
const char *bts_why(void);

#ifdef __cplusplus
}
#endif

#endif
