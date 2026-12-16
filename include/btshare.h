/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * btshare: several programs on one Bluetooth adapter, with no daemon in charge.
 *
 * A program joins an adapter, adds what it offers, connects to other devices, and leaves. The
 * library follows the rules that make this safe next to other programs that use it
 * (docs/DESIGN.md). This file has join and leave; the rest follows.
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
 *   EPERM   not allowed (root, or CAP_NET_ADMIN and write access to the directories)
 *   EINVAL  the name
 */
struct bts *bts_join(const struct bts_config *config);

/* Leave: what this program added is taken away. The adapter stays as it is, for the others. */
void bts_leave(struct bts *b);

int bts_fd(struct bts *b);
int bts_dispatch(struct bts *b);	/* 0, or -1: the management socket has failed */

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
