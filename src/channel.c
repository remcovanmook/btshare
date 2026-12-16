// SPDX-License-Identifier: BSD-2-Clause
/*
 * Channels: listeners, and connections to other devices.
 *
 * These are the kernel's own Bluetooth sockets. They need no coordination between programs: the
 * kernel lets one program listen on a PSM or an RFCOMM channel and refuses the next, and a
 * program that connects to a device gets a channel on the link that is there, or a new link.
 * What the library adds is the rules around them: the keys are loaded before a connection, the
 * sockets are bound to the adapter that was joined, and nothing ever ends a link except the
 * kernel, when the last channel on it has been closed.
 */
#define _GNU_SOURCE
#include <endian.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <unistd.h>

#include "internal.h"

#define CID_ATT		4
#define PSM_FIRST	0x80	/* the LE PSMs that are nobody's by assignment */
#define PSM_LAST	0xff

static int level(enum bts_security s)
{
	return s == BTS_SEC_AUTHENTICATED ? 3 : s == BTS_SEC_ENCRYPTED ? 2 : 1;
}

/* A socket for TRANSPORT, with the security asked for. */
static int channel_socket(enum bts_transport transport, enum bts_security security)
{
	struct bt_security sec = { .level = (uint8_t)level(security) };
	int fd = transport == BTS_RFCOMM ? socket(AF_BLUETOOTH, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, BTPROTO_RFCOMM) :
					   socket(AF_BLUETOOTH, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, BTPROTO_L2CAP);

	if (fd < 0) {
		bts_fail(errno, "a Bluetooth socket: %s", strerror(errno));
		return -1;
	}
	if (setsockopt(fd, SOL_BLUETOOTH, BT_SECURITY, &sec, sizeof(sec)) < 0) {
		bts_fail(errno, "the channel's security: %s", strerror(errno));
		close(fd);
		return -1;
	}
	return fd;
}

/* Bind FD to the adapter, at NUMBER (0 with CID: a fixed channel). 0, or -1 with errno. */
static int bind_here(struct bts *b, int fd, enum bts_transport transport, unsigned number, unsigned cid)
{
	if (transport == BTS_RFCOMM) {
		struct sockaddr_rc a = { .rc_family = AF_BLUETOOTH, .rc_channel = (uint8_t)number };

		memcpy(a.rc_bdaddr, b->addr, 6);
		return bind(fd, (struct sockaddr *)&a, sizeof(a));
	}
	struct sockaddr_l2 a = { .l2_family = AF_BLUETOOTH, .l2_psm = htole16((uint16_t)number), .l2_cid = htole16((uint16_t)cid),
				 .l2_bdaddr_type = BDADDR_LE_PUBLIC };

	memcpy(a.l2_bdaddr, b->addr, 6);
	return bind(fd, (struct sockaddr *)&a, sizeof(a));
}

#ifndef BTS_NO_LISTEN
/* ---- listeners ---- */

struct bts_item *bts_listen_add(struct bts *b, const struct bts_listen *l)
{
	struct epoll_event ev = { .events = EPOLLIN };
	unsigned first, last, n;
	struct bts_item *it;
	int fd, e;

	if (l->transport == BTS_L2CAP) {
		first = PSM_FIRST;
		last = PSM_LAST;
	} else if (l->transport == BTS_RFCOMM) {
		first = 1;
		last = 30;
	} else {
		bts_fail(EINVAL, "a listener is for an L2CAP PSM or an RFCOMM channel");
		return NULL;
	}
	if (l->number && (l->number < first || l->number > last)) {
		bts_fail(EINVAL, l->transport == BTS_L2CAP ? "an LE PSM to listen on: 0x80 to 0xff" : "an RFCOMM channel: 1 to 30");
		return NULL;
	}
	fd = channel_socket(l->transport, l->security);
	if (fd < 0)
		return NULL;
	/* the kernel says whether a number is free: the bind fails when a program listens on it */
	for (n = l->number ? l->number : first; ; n++) {
		if (bind_here(b, fd, l->transport, n, 0) == 0)
			break;
		e = errno;
		if (e != EADDRINUSE || l->number || n == last) {
			close(fd);
			if (e == EADDRINUSE)
				bts_fail(EADDRINUSE, l->number ? "another program listens on that number already" :
					 "every number is taken by a listener");
			else
				bts_fail(e, "the listener: %s", strerror(e));
			return NULL;
		}
	}
	it = calloc(1, sizeof(*it));
	if (!it || listen(fd, 8) < 0 || epoll_ctl(b->ep, EPOLL_CTL_ADD, fd, &ev) < 0) {
		e = errno;
		free(it);
		close(fd);
		bts_fail(e, "the listener: %s", strerror(e));
		return NULL;
	}
	/* a device can only open an RFCOMM channel on an adapter that answers when it is called */
	if (l->transport == BTS_RFCOMM && b->index >= 0 && (b->settings & SET_BREDR) && !(b->settings & SET_CONNECTABLE))
		b->set_connectable = bts_set_on(b, OP_SET_CONNECTABLE, "connectable") == 0 || b->set_connectable;
	it->b = b;
	it->kind = BTS_LISTEN;
	it->claim = -1;
	if (l->service_uuid && l->transport == BTS_RFCOMM) {
		it->claim = bts_sdp_publish(b, l->service_uuid, l->service_uuid_len, n, l->service_name, it->record, sizeof(it->record));
		if (it->claim < 0) {
			e = errno;
			epoll_ctl(b->ep, EPOLL_CTL_DEL, fd, NULL);
			close(fd);
			free(it);
			errno = e;
			return NULL;
		}
	}
	it->fd = fd;
	it->transport = l->transport;
	it->number = n;
	it->accepted = l->accepted;
	it->state = BTS_ITEM_UP;
	it->told = BTS_ITEM_PENDING;
	it->next = b->items;
	b->items = it;
	b->generation++;
	return it;
}

/* The record alone, for a service that the program listens for with a socket of its own. */
struct bts_item *bts_record_add(struct bts *b, const struct bts_record *r)
{
	struct bts_item *it;

	if (r->channel < 1 || r->channel > 30 || !r->service_uuid) {
		bts_fail(EINVAL, "a record: an RFCOMM channel (1 to 30) and the service's UUID");
		return NULL;
	}
	it = calloc(1, sizeof(*it));
	if (!it)
		return NULL;
	it->claim = bts_sdp_publish(b, r->service_uuid, r->service_uuid_len, r->channel, r->service_name, it->record, sizeof(it->record));
	if (it->claim < 0) {
		int e = errno;

		free(it);
		errno = e;
		return NULL;
	}
	if (b->index >= 0 && (b->settings & SET_BREDR) && !(b->settings & SET_CONNECTABLE))
		b->set_connectable = bts_set_on(b, OP_SET_CONNECTABLE, "connectable") == 0 || b->set_connectable;
	it->b = b;
	it->kind = BTS_RECORD;
	it->fd = -1;
	it->transport = BTS_RFCOMM;
	it->number = r->channel;
	it->state = BTS_ITEM_UP;
	it->told = BTS_ITEM_PENDING;
	it->next = b->items;
	b->items = it;
	b->generation++;
	return it;
}

void bts_listen_remove(struct bts_item *it)
{
	if (it->claim >= 0)
		bts_sdp_unpublish(it->b, it->record, it->claim);
	if (it->fd < 0)
		return;		/* a record alone */
	epoll_ctl(it->b->ep, EPOLL_CTL_DEL, it->fd, NULL);
	close(it->fd);
}

unsigned bts_number(const struct bts_item *it)
{
	return it->kind == BTS_LISTEN ? it->number : 0;
}

/* The connections that have come in: from bts_dispatch(). A listener's function may add and remove items. */
void bts_listen_work(struct bts *b)
{
	struct bts_item *it;
	struct bts_peer peer;
	char address[18];
	unsigned gen;
	int fd;

again:
	gen = b->generation;
	for (it = b->items; it; it = it->next) {
		union { struct sockaddr sa; struct sockaddr_l2 l2; struct sockaddr_rc rc; } a;
		socklen_t len = sizeof(a);

		if (it->kind != BTS_LISTEN)
			continue;
		memset(&a, 0, sizeof(a));
		fd = accept4(it->fd, &a.sa, &len, SOCK_CLOEXEC | SOCK_NONBLOCK);
		if (fd < 0)
			continue;
		if (!it->accepted) {
			close(fd);
			goto again;
		}
		bts_addr_str(address, it->transport == BTS_RFCOMM ? a.rc.rc_bdaddr : a.l2.l2_bdaddr);
		peer.address = address;
		peer.random = it->transport != BTS_RFCOMM && a.l2.l2_bdaddr_type == BDADDR_LE_RANDOM;
		{	/* the channel is a use of the device, until bts_disconnect() */
			uint8_t who[7];

			memcpy(who, it->transport == BTS_RFCOMM ? a.rc.rc_bdaddr : a.l2.l2_bdaddr, 6);
			who[6] = (uint8_t)(it->transport == BTS_RFCOMM ? BDADDR_BREDR : a.l2.l2_bdaddr_type);
			bts_use_add(b, who, fd);
		}
		it->accepted(it, fd, &peer, it->user);
		if (gen != b->generation)
			goto again;
		goto again;	/* this listener may have more */
	}
}

#endif

/* ---- connections ---- */

#define ANSWER_MS	3000	/* a link is up and the channel's request has had no answer: ask again */
#define TRIES		3
#define GIVE_UP_MS	30000
#define SETTLE_MS	200	/* between the link's coming up and the first request on it */

struct bts_attempt {
	struct bts_attempt *next;
	int fd;
	uint8_t peer[6];
	char address[18];
	int random;
	enum bts_transport transport;
	unsigned number;
	enum bts_security security;
	void (*done)(struct bts *b, int fd, void *user);
	void *user;
	int tries, pair, pairing;	/* pairing: the pairing is under way, no socket yet */
	int err;		/* why the pairing failed */
	int link_fd;		/* the socket that brings the link up first (see proceed()); -1: none */
	int64_t link_up;		/* when it did; 0: not yet */
	int64_t started, linked;	/* linked: since when a link to the device is known to be up; 0: not known */
};

/* One try: a socket, connecting. 0, or -1 with bts_why(). */
static void link_close(struct bts *b, struct bts_attempt *at);

static int attempt_start(struct bts *b, struct bts_attempt *at)
{
	struct epoll_event ev = { .events = EPOLLOUT };
	int fd, r;

	if (at->transport == BTS_GATT)
		link_close(b, at);	/* a device has one GATT channel: the one that brought the link up makes way */
	fd = channel_socket(at->transport, at->security);
	if (fd < 0)
		return -1;
	if (bind_here(b, fd, at->transport, 0, at->transport == BTS_GATT ? CID_ATT : 0) < 0) {
		bts_fail(errno, "the channel: %s", strerror(errno));
		close(fd);
		return -1;
	}
	if (at->transport == BTS_RFCOMM) {
		struct sockaddr_rc a = { .rc_family = AF_BLUETOOTH, .rc_channel = (uint8_t)at->number };

		memcpy(a.rc_bdaddr, at->peer, 6);
		r = connect(fd, (struct sockaddr *)&a, sizeof(a));
	} else {
		struct sockaddr_l2 a = { .l2_family = AF_BLUETOOTH,
					 .l2_psm = htole16((uint16_t)(at->transport == BTS_GATT ? 0 : at->number)),
					 .l2_cid = htole16(at->transport == BTS_GATT ? CID_ATT : 0),
					 .l2_bdaddr_type = at->random ? BDADDR_LE_RANDOM : BDADDR_LE_PUBLIC };

		memcpy(a.l2_bdaddr, at->peer, 6);
		r = connect(fd, (struct sockaddr *)&a, sizeof(a));
	}
	if (r < 0 && errno != EINPROGRESS) {
		int e = errno;

		close(fd);
		bts_fail(e, e == EBUSY ? "another program has the GATT channel to %s" : "connecting to %s: %s", at->address, strerror(e));
		return -1;
	}
	if (epoll_ctl(b->ep, EPOLL_CTL_ADD, fd, &ev) < 0) {
		bts_fail(errno, "epoll: %s", strerror(errno));
		close(fd);
		return -1;
	}
	at->fd = fd;
	return 0;
}

/* Is a link to PEER up now? Get Connections: a count, then addresses with their types. */
static int linked_now(struct bts *b, const uint8_t peer[6])
{
	uint8_t rsp[2 + 7 * 32];
	size_t n, i;

	if (bts_mgmt_cmd(b, (unsigned)b->index, OP_GET_CONNECTIONS, NULL, 0, rsp, sizeof(rsp), &n) != 0 || n < 2)
		return 0;
	for (i = 2; i + 7 <= n; i += 7)
		if (!memcmp(rsp + i, peer, 6))
			return 1;
	return 0;
}

/*
 * A device can lose the first packet that comes right as a link comes up (Linux with a USB
 * adapter does: its kernel gets the packet before it knows of the link). A request for a channel
 * is such a packet, and so is the first of a pairing. So over LE the link is brought up first,
 * with a socket on the GATT channel, which is opened without any packet; the request follows a
 * moment later, on a link that both sides know. The socket is closed when the attempt is over.
 * When another program has the GATT channel to the device, the link is up already.
 */
static void link_first(struct bts *b, struct bts_attempt *at)
{
	struct sockaddr_l2 a = { .l2_family = AF_BLUETOOTH, .l2_cid = htole16(CID_ATT),
				 .l2_bdaddr_type = at->random ? BDADDR_LE_RANDOM : BDADDR_LE_PUBLIC };
	struct epoll_event ev = { .events = EPOLLOUT };
	int fd = channel_socket(BTS_GATT, BTS_SEC_NONE);

	at->link_fd = -1;
	if (fd < 0)
		return;
	memcpy(a.l2_bdaddr, at->peer, 6);
	if (bind_here(b, fd, BTS_GATT, 0, CID_ATT) < 0 || (connect(fd, (struct sockaddr *)&a, sizeof(a)) < 0 && errno != EINPROGRESS) ||
	    epoll_ctl(b->ep, EPOLL_CTL_ADD, fd, &ev) < 0) {
		close(fd);	/* busy: another program has it, and the link with it */
		return;
	}
	at->link_fd = fd;
}

static void link_close(struct bts *b, struct bts_attempt *at)
{
	if (at->link_fd < 0)
		return;
	epoll_ctl(b->ep, EPOLL_CTL_DEL, at->link_fd, NULL);
	close(at->link_fd);
	at->link_fd = -1;
}

static void paired(struct bts *b, void *ctx, int status);

/* The link is there, or needs no bringing up: the pairing if one was asked for, else the channel. 0, or -1 with bts_why(). */
static int proceed(struct bts *b, struct bts_attempt *at)
{
	at->started = bts_now_ms();
	if (at->pair > 0) {	/* the kernel says at once when the devices are paired already */
		int type = at->transport == BTS_RFCOMM ? BDADDR_BREDR : at->random ? BDADDR_LE_RANDOM : BDADDR_LE_PUBLIC;

		if (bts_pair_start(b, at->peer, type, paired, at) < 0)
			return -1;
		at->pairing = 1;
		return 0;
	}
	at->linked = at->link_up || linked_now(b, at->peer) ? at->started : 0;
	return attempt_start(b, at);
}

/* The pairing before a connection has ended: now the connection, or the failure. */
static void paired(struct bts *b, void *ctx, int status)
{
	struct bts_attempt *at = ctx;

	at->pairing = 0;
	at->pair = 0;	/* done: now the channel */
	at->started = bts_now_ms();
	at->linked = at->started;	/* the pairing made the link, or found it */
	if (status == 0 && attempt_start(b, at) == 0)
		return;
	if (status)
		bts_fail(status < 0 ? EHOSTUNREACH : EACCES,
			 status < 0 ? "%s did not answer the pairing" : "%s did not let us pair (is it in pairing mode?)", at->address);
	at->err = errno;
	at->pair = -1;	/* over, with the reason in bts_why(): bts_connect_work() reports it */
}

int bts_connect(struct bts *b, const struct bts_target *t)
{
	struct bts_attempt *at;

	if (b->index < 0) {
		bts_fail(ENODEV, "the adapter has gone");
		return -1;
	}
	at = calloc(1, sizeof(*at));
	if (!at)
		return -1;
	if (!t || !t->done || !t->address || bts_addr_parse(t->address, at->peer) < 0) {
		free(at);
		bts_fail(EINVAL, "a device's address (AA:BB:CC:DD:EE:FF) and a function for the result");
		return -1;
	}
	if ((t->transport == BTS_L2CAP && (t->number < 1 || t->number > 0xff)) ||
	    (t->transport == BTS_RFCOMM && (t->number < 1 || t->number > 30)) ||
	    (t->transport != BTS_L2CAP && t->transport != BTS_RFCOMM && t->transport != BTS_GATT)) {
		free(at);
		bts_fail(EINVAL, "a channel to connect to: an LE PSM (1 to 0xff), an RFCOMM channel (1 to 30), or the GATT channel");
		return -1;
	}
	bts_addr_str(at->address, at->peer);
	at->random = t->random;
	at->transport = t->transport;
	at->number = t->number;
	at->security = t->security;
	at->done = t->done;
	at->user = t->user;
	at->started = bts_now_ms();
	at->fd = -1;
	at->pair = t->pair;
	/* another program may have loaded a list without a key that has been stored since */
	if (bts_load_keys(b) < 0) {
		free(at);
		return -1;
	}
	at->link_fd = -1;
	/*
	 * An L2CAP channel's request and a pairing's are the first packet on a new link, which the
	 * device may lose: the link first. (An RFCOMM link is classic Bluetooth, and a GATT channel
	 * that does not pair sends nothing by itself.)
	 */
	if ((at->transport == BTS_L2CAP || (at->transport == BTS_GATT && at->pair > 0)) && !linked_now(b, at->peer))
		link_first(b, at);
	if (at->link_fd < 0 && proceed(b, at) < 0) {
		free(at);
		return -1;
	}
	at->next = b->attempts;
	b->attempts = at;
	bts_arm(b);
	return 0;
}

static void attempt_close(struct bts *b, struct bts_attempt *at)
{
	if (at->fd >= 0) {
		epoll_ctl(b->ep, EPOLL_CTL_DEL, at->fd, NULL);
		close(at->fd);
		at->fd = -1;
	}
}

/* When the next attempt wants looking at. */
int64_t bts_connect_due(struct bts *b)
{
	struct bts_attempt *at;
	int64_t first = 0, due;

	for (at = b->attempts; at; at = at->next) {
		if (at->pairing)
			continue;
		if (at->link_fd >= 0 && at->fd < 0 && at->pair >= 0) {
			due = at->link_up ? at->link_up + SETTLE_MS : at->started + GIVE_UP_MS;
			if (!first || due < first)
				first = due;
			continue;
		}
		due = at->pair < 0 ? bts_now_ms() : at->linked && at->tries + 1 < TRIES ? at->linked + ANSWER_MS : at->started + GIVE_UP_MS;
		if (!first || due < first)
			first = due;
	}
	return first;
}

/* A link to a device has come up: an attempt to it should have its answer soon. */
void bts_connect_event(struct bts *b, unsigned ev, const uint8_t *p, size_t n)
{
	struct bts_attempt *at;

	if (ev != EV_DEVICE_CONNECTED || n < 6)
		return;
	for (at = b->attempts; at; at = at->next)
		if (!memcmp(at->peer, p, 6) && !at->linked)
			at->linked = bts_now_ms();
}

static void explain(const char *address, int e)
{
	bts_fail(e, e == ECONNREFUSED ? "%s refused the channel (nothing listens there, or it asks for more security)" :
		 e == EHOSTDOWN || e == ETIMEDOUT ? "%s did not answer" :
		 e == EACCES || e == EPERM || e == ECONNABORTED ? "the link to %s could not be encrypted: are the devices paired?" :
		 e == EBUSY ? "another program has the GATT channel to %s" : "connecting to %s failed", address);
}

/* The attempts that have an answer, or have waited long enough: from bts_dispatch(). */
void bts_connect_work(struct bts *b)
{
	struct bts_attempt **link, *at;
	int64_t now = bts_now_ms();

again:
	for (link = &b->attempts; (at = *link); link = &at->next) {
		struct pollfd p = { .fd = at->fd, .events = POLLOUT };
		int fd = -1, e = 0, over = 0, said = 0;
		socklen_t len = sizeof(e);

		if (at->pairing)
			continue;
		if (at->link_fd >= 0 && at->fd < 0 && at->pair >= 0) {	/* the link is being brought up */
			struct pollfd lp = { .fd = at->link_fd, .events = POLLOUT };

			if (!at->link_up && poll(&lp, 1, 0) > 0) {
				e = 0;
				getsockopt(at->link_fd, SOL_SOCKET, SO_ERROR, &e, &len);
				if (e) {	/* no link: the device is not there */
					over = 1;
					goto report;
				}
				at->link_up = now;
				epoll_ctl(b->ep, EPOLL_CTL_DEL, at->link_fd, NULL);	/* it has said what it had to say */
			}
			if (at->link_up && now - at->link_up >= SETTLE_MS) {
				if (proceed(b, at) < 0) {
					at->err = errno;
					over = said = 1;
					goto report;
				}
			} else if (now - at->started >= GIVE_UP_MS) {
				e = ETIMEDOUT;
				over = 1;
				goto report;
			}
			continue;
		}
		if (at->pair < 0) {	/* the pairing failed, and said why */
			over = said = 1;
		} else if (poll(&p, 1, 0) > 0) {
			if (getsockopt(at->fd, SOL_SOCKET, SO_ERROR, &e, &len) < 0)
				e = errno;
			over = 1;
			if (!e) {
				fd = at->fd;
				epoll_ctl(b->ep, EPOLL_CTL_DEL, fd, NULL);
				at->fd = -1;
			}
		} else if (now - at->started >= GIVE_UP_MS) {
			e = ETIMEDOUT;
			over = 1;
		} else if (at->linked && now - at->linked >= ANSWER_MS && at->tries + 1 < TRIES) {
			/* the request was lost on the way: the link is there, so the next one is answered at once */
			attempt_close(b, at);
			at->tries++;
			at->linked = now;
			if (attempt_start(b, at) < 0) {
				e = errno;
				over = 1;
			}
		}
report:
		if (!over)
			continue;
		*link = at->next;
		attempt_close(b, at);
		link_close(b, at);
		if (fd < 0 && !said)
			explain(at->address, e);
		else if (fd < 0)
			errno = at->err;	/* bts_why() still has the words */
		if (fd >= 0) {
			uint8_t who[7];

			memcpy(who, at->peer, 6);
			who[6] = (uint8_t)(at->transport == BTS_RFCOMM ? BDADDR_BREDR : at->random ? BDADDR_LE_RANDOM : BDADDR_LE_PUBLIC);
			bts_use_add(b, who, fd);
		}
		at->done(b, fd, at->user);	/* it may connect again, or leave */
		free(at);
		goto again;
	}
}

/* At the leave: the attempts end without a word. */
void bts_connect_drop(struct bts *b)
{
	struct bts_attempt *at;

	while ((at = b->attempts)) {
		b->attempts = at->next;
		if (at->pairing)
			bts_pair_cancel(b, at);
		link_close(b, at);
		attempt_close(b, at);
		free(at);
	}
}

/* Close a channel that btshare handed out. The device's link is ended when nobody uses it any more. */
void bts_disconnect(struct bts *b, int fd)
{
	close(fd);	/* first: the kernel is to see the channel gone before the link is asked about */
	bts_use_fd(b, fd);
}
