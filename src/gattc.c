// SPDX-License-Identifier: BSD-2-Clause
/*
 * A GATT client: the services of another device.
 *
 * The connection is a channel like any other (channel.c, the GATT channel of an LE link), and
 * what goes over it is the Attribute Protocol: one request at a time, each with one answer, and
 * notifications in between. After the connection the client asks what the device has: its
 * primary services, their characteristics, and for each characteristic that can notify the
 * descriptor through which a client subscribes. Then the program's reads and writes are sent,
 * in the order they were asked for.
 *
 * The first request on a new link can be lost on the way (DESIGN.md). So the first one waits a
 * moment after the link has come up, and is sent again when it has no answer: the device has
 * not seen it then.
 *
 * The same channel carries the device's own requests, when it looks for services here. A client
 * has none to offer: it says so, and answers the one request it must (the size of a packet).
 */
#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <unistd.h>

#include "internal.h"

#define ATT_MTU		247
#define SETTLE_MS	200
#define FIRST_MS	2000	/* the first request again after this, FIRST_TRIES times in all */
#define FIRST_TRIES	3
#define ANSWER_MS	30000	/* the protocol's own limit for an answer */
#define MAX_SERVICES	32
#define MAX_CHRCS	64
#define MAX_DESCS	96
#define MAX_VALUE	512

enum { P_CONNECTING, P_SETTLE, P_MTU, P_SERVICES, P_CHRCS, P_DESCS, P_READY };
enum { R_READ, R_WRITE, R_COMMAND, R_LONG };

struct req {
	struct req *next;
	int kind;
	unsigned handle, len;
	uint8_t pdu[3 + MAX_VALUE];
	void (*read_done)(struct bts_gattc *g, int status, const unsigned char *data, unsigned len, void *user);
	void (*done)(struct bts_gattc *g, int status, void *user);
	void *user;
	uint8_t value[MAX_VALUE];
	unsigned value_len;
	unsigned off;		/* a write in parts: how much the device has */
};

struct bts_gattc {
	struct bts_gattc *next;
	struct bts *b;
	int fd, phase, tries, gone, closed;
	char address[18];
	void (*connected)(struct bts *b, struct bts_gattc *g, void *user);
	void (*disconnected)(struct bts_gattc *g, void *user);
	void (*notified)(struct bts_gattc *g, unsigned handle, const unsigned char *data, unsigned len, void *user);
	void *user;
	unsigned mtu, cursor;
	int64_t due;		/* of the phase before P_READY */
	struct { unsigned start, end, ulen; uint8_t uuid[16]; } services[MAX_SERVICES];
	unsigned n_services;
	struct bts_gattc_chrc chrcs[MAX_CHRCS];
	unsigned decl[MAX_CHRCS], ccc[MAX_CHRCS], n_chrcs;
	struct bts_gattc_desc descs[MAX_DESCS];
	unsigned n_descs;
	struct req *queue, *tail;
	int waiting;		/* the first in the queue has been sent */
	int64_t answer_due;
};

static void send_pdu(struct bts_gattc *g, const uint8_t *p, size_t n)
{
	if (write(g->fd, p, n) < 0 && errno != EAGAIN)
		g->gone = 1;
}

static void put_uuid(uint8_t out[16], const uint8_t *air, unsigned len)
{
	unsigned i;

	for (i = 0; i < len; i++)	/* on air the last byte comes first */
		out[i] = air[len - 1 - i];
}

/* ---- finding out what the device has ---- */

static void ask(struct bts_gattc *g, unsigned op, unsigned type)
{
	uint8_t p[7] = { (uint8_t)op, (uint8_t)g->cursor, (uint8_t)(g->cursor >> 8), 0xff, 0xff, (uint8_t)type, (uint8_t)(type >> 8) };

	send_pdu(g, p, sizeof(p));
	g->due = bts_now_ms() + ANSWER_MS;
}

/* Find Information: every attribute from the cursor on, with its type. What is no service and no characteristic is a descriptor. */
static void find_info(struct bts_gattc *g)
{
	uint8_t p[5] = { 0x04, (uint8_t)g->cursor, (uint8_t)(g->cursor >> 8), 0xff, 0xff };

	send_pdu(g, p, sizeof(p));
	g->due = bts_now_ms() + ANSWER_MS;
}

static void next_phase(struct bts_gattc *g)
{
	g->cursor = 1;
	g->phase++;
	if (g->phase == P_SERVICES)
		ask(g, 0x10, 0x2800);
	else if (g->phase == P_CHRCS)
		ask(g, 0x08, 0x2803);
	else if (g->phase == P_DESCS)
		find_info(g);
	else {
		g->due = 0;
		g->connected(g->b, g, g->user);	/* P_READY */
	}
}

/* An answer while the device's table is being read. ERR: the device has no more of the kind asked for. */
static void discovered(struct bts_gattc *g, const uint8_t *p, size_t n, int err)
{
	unsigned each = n >= 2 ? p[1] : 0, last = 0, k;
	size_t i;

	if (g->phase == P_MTU) {
		g->mtu = !err && n >= 3 && (unsigned)(p[1] | p[2] << 8) < ATT_MTU ? (unsigned)(p[1] | p[2] << 8) : err ? 23 : ATT_MTU;
		if (g->mtu < 23)
			g->mtu = 23;
		next_phase(g);
		return;
	}
	if (err || each < 2) {	/* an entry starts with a handle: one shorter than that is none, and would be read past the packet */
		next_phase(g);
		return;
	}
	if (g->phase == P_DESCS) {	/* p[1]: 1 for 16-bit types, 2 for 128-bit ones */
		unsigned ulen = each == 1 ? 2 : 16;

		for (i = 2; (each == 1 || each == 2) && i + 2 + ulen <= n; i += 2 + ulen) {
			const uint8_t *e = p + i;
			unsigned h = e[0] | e[1] << 8, type = ulen == 2 ? (unsigned)(e[2] | e[3] << 8) : 0, of = 0;

			last = h;
			if (type == 0x2800 || type == 0x2801 || type == 0x2802 || type == 0x2803)
				continue;
			for (k = 0; k < g->n_chrcs; k++) {	/* the characteristic before it; its own value is no descriptor */
				if (g->chrcs[k].handle == h)
					break;
				if (g->chrcs[k].handle < h && g->chrcs[k].handle > of)
					of = g->chrcs[k].handle;
			}
			if (k < g->n_chrcs || !of)
				continue;
			if (type == 0x2902)
				for (k = 0; k < g->n_chrcs; k++)
					if (g->chrcs[k].handle == of)
						g->ccc[k] = h;
			if (g->n_descs < MAX_DESCS) {
				struct bts_gattc_desc *d = &g->descs[g->n_descs++];

				d->handle = h;
				d->characteristic = of;
				d->uuid_len = ulen;
				memset(d->uuid, 0, sizeof(d->uuid));
				put_uuid(d->uuid, e + 2, ulen);
			}
		}
		if (!last || last == 0xffff) {
			next_phase(g);
			return;
		}
		g->cursor = last + 1;
		find_info(g);
		return;
	}
	for (i = 2; i + each <= n; i += each) {
		const uint8_t *e = p + i;
		unsigned h = e[0] | e[1] << 8;

		last = h;
		if (g->phase == P_SERVICES && (each == 6 || each == 20) && g->n_services < MAX_SERVICES) {
			g->services[g->n_services].start = h;
			g->services[g->n_services].end = last = e[2] | e[3] << 8;
			g->services[g->n_services].ulen = each - 4;
			put_uuid(g->services[g->n_services].uuid, e + 4, each - 4);
			g->n_services++;
		} else if (g->phase == P_CHRCS && (each == 7 || each == 21) && g->n_chrcs < MAX_CHRCS) {
			struct bts_gattc_chrc *c = &g->chrcs[g->n_chrcs];

			memset(c, 0, sizeof(*c));
			c->properties = e[2];
			c->handle = e[3] | e[4] << 8;
			c->uuid_len = each - 5;
			put_uuid(c->uuid, e + 5, each - 5);
			for (k = 0; k < g->n_services; k++)
				if (h >= g->services[k].start && h <= g->services[k].end) {
					c->service_len = g->services[k].ulen;
					memcpy(c->service, g->services[k].uuid, 16);
					c->service_handle = g->services[k].start;
				}
			g->decl[g->n_chrcs] = h;
			g->ccc[g->n_chrcs++] = 0;
		}
	}
	if (!last || last == 0xffff) {
		next_phase(g);
		return;
	}
	g->cursor = last + 1;
	ask(g, p[0] - 1u, g->phase == P_SERVICES ? 0x2800 : 0x2803);
}

/* ---- the program's requests ---- */

static void finish(struct bts_gattc *g, int status)
{
	struct req *r = g->queue;

	g->queue = r->next;
	if (!g->queue)
		g->tail = NULL;
	g->waiting = 0;
	if (r->kind == R_READ) {
		if (r->read_done)
			r->read_done(g, status, r->value, status ? 0 : r->value_len, r->user);
	} else if (r->done)
		r->done(g, status, r->user);
	free(r);
}

/* The next part of a write in parts, or the word to carry it out. */
static void prepare(struct bts_gattc *g, struct req *r)
{
	unsigned part = r->value_len - r->off;

	if (!part) {
		r->pdu[0] = 0x18;
		r->pdu[1] = 1;
		r->len = 2;
		return;
	}
	if (part > g->mtu - 5)
		part = g->mtu - 5;
	r->pdu[0] = 0x16;
	r->pdu[1] = (uint8_t)r->handle;
	r->pdu[2] = (uint8_t)(r->handle >> 8);
	r->pdu[3] = (uint8_t)r->off;
	r->pdu[4] = (uint8_t)(r->off >> 8);
	memcpy(r->pdu + 5, r->value + r->off, part);
	r->len = 5 + part;
}

static void send_next(struct bts_gattc *g)
{
	while (g->queue && !g->waiting && !g->gone && !g->closed) {
		struct req *r = g->queue;

		send_pdu(g, r->pdu, r->len);
		if (r->kind == R_COMMAND) {	/* no answer comes */
			finish(g, 0);
			continue;
		}
		g->waiting = 1;
		g->answer_due = bts_now_ms() + ANSWER_MS;
	}
}

static void answered(struct bts_gattc *g, const uint8_t *p, size_t n)
{
	struct req *r = g->queue;

	if (!r || !g->waiting)
		return;
	if (p[0] == 0x01) {	/* an error: the request's opcode, its handle, the code */
		int code = n >= 5 ? p[4] : 0x0e;

		/* a long value that ends exactly at a packet's end: the next part is refused, and the value is whole */
		if (r->kind == R_READ && r->value_len && n >= 2 && p[1] == 0x0c)
			code = 0;
		finish(g, code);
		return;
	}
	if (r->kind == R_READ && (p[0] == 0x0b || p[0] == 0x0d)) {
		size_t got = n - 1, room = sizeof(r->value) - r->value_len;

		if (got > room)
			got = room;
		memcpy(r->value + r->value_len, p + 1, got);
		r->value_len += (unsigned)got;
		if (n == g->mtu && r->value_len < sizeof(r->value)) {	/* a full packet: there may be more */
			uint8_t blob[5] = { 0x0c, (uint8_t)r->handle, (uint8_t)(r->handle >> 8), (uint8_t)r->value_len, (uint8_t)(r->value_len >> 8) };

			send_pdu(g, blob, sizeof(blob));
			g->answer_due = bts_now_ms() + ANSWER_MS;
			return;
		}
		finish(g, 0);
	} else if (r->kind == R_WRITE && p[0] == 0x13)
		finish(g, 0);
	else if (r->kind == R_LONG && p[0] == 0x17) {	/* the part came back: the next one */
		r->off += r->len - 5;
		prepare(g, r);
		send_pdu(g, r->pdu, r->len);
		g->answer_due = bts_now_ms() + ANSWER_MS;
	} else if (r->kind == R_LONG && p[0] == 0x19)
		finish(g, 0);
}

static struct req *queue(struct bts_gattc *g, int kind, unsigned handle)
{
	struct req *r;

	if (g->phase != P_READY || g->gone || g->closed) {
		bts_fail(ENOTCONN, "the GATT connection to %s is not there", g->address);
		return NULL;
	}
	r = calloc(1, sizeof(*r));
	if (!r)
		return NULL;
	r->kind = kind;
	r->handle = handle;
	r->pdu[1] = (uint8_t)handle;
	r->pdu[2] = (uint8_t)(handle >> 8);
	r->len = 3;
	if (g->tail)
		g->tail->next = r;
	else
		g->queue = r;
	g->tail = r;
	return r;
}

int bts_gattc_read(struct bts_gattc *g, unsigned handle,
		   void (*done)(struct bts_gattc *g, int status, const unsigned char *data, unsigned len, void *user), void *user)
{
	struct req *r = queue(g, R_READ, handle);

	if (!r)
		return -1;
	r->pdu[0] = 0x0a;
	r->read_done = done;
	r->user = user;
	bts_arm(g->b);
	return 0;
}

int bts_gattc_write(struct bts_gattc *g, unsigned handle, const void *data, unsigned len, int with_answer,
		    void (*done)(struct bts_gattc *g, int status, void *user), void *user)
{
	struct req *r;

	if (len > MAX_VALUE || (!with_answer && len > g->mtu - 3)) {
		bts_fail(EMSGSIZE, "a write to %s holds at most %u bytes", g->address, with_answer ? MAX_VALUE : g->mtu - 3);
		return -1;
	}
	if (len > g->mtu - 3) {	/* longer than a packet: in parts, which the device puts together */
		r = queue(g, R_LONG, handle);
		if (!r)
			return -1;
		memcpy(r->value, data, len);
		r->value_len = len;
		prepare(g, r);
		r->done = done;
		r->user = user;
		bts_arm(g->b);
		return 0;
	}
	r = queue(g, with_answer ? R_WRITE : R_COMMAND, handle);
	if (!r)
		return -1;
	r->pdu[0] = with_answer ? 0x12 : 0x52;
	memcpy(r->pdu + 3, data, len);
	r->len = 3 + len;
	r->done = done;
	r->user = user;
	bts_arm(g->b);
	return 0;
}

int bts_gattc_subscribe(struct bts_gattc *g, unsigned handle, int on,
			void (*done)(struct bts_gattc *g, int status, void *user), void *user)
{
	uint8_t value[2] = { 0, 0 };
	unsigned k;

	for (k = 0; k < g->n_chrcs && g->chrcs[k].handle != handle; k++)
		;
	if (k == g->n_chrcs || !g->ccc[k]) {
		bts_fail(ENOTSUP, "that characteristic of %s does not notify", g->address);
		return -1;
	}
	if (on)		/* notifications where it has them, else indications */
		value[0] = g->chrcs[k].properties & BTS_CHRC_NOTIFY ? 1 : 2;
	return bts_gattc_write(g, g->ccc[k], value, 2, 1, done, user);
}

unsigned bts_gattc_table(const struct bts_gattc *g, const struct bts_gattc_chrc **chrcs)
{
	*chrcs = g->chrcs;
	return g->n_chrcs;
}

unsigned bts_gattc_descriptors(const struct bts_gattc *g, const struct bts_gattc_desc **descs)
{
	*descs = g->descs;
	return g->n_descs;
}

unsigned bts_gattc_mtu(const struct bts_gattc *g)
{
	return g->mtu;
}

void bts_gattc_close(struct bts_gattc *g)
{
	g->closed = 1;
	bts_arm(g->b);
}

/* ---- the connection ---- */

/* One packet from the device. */
static void packet(struct bts_gattc *g, const uint8_t *p, size_t n)
{
	static const uint8_t first[3] = { 0x02, ATT_MTU & 0xff, ATT_MTU >> 8 };
	uint8_t out[5];

	switch (p[0]) {
	case 0x1b:	/* a notification */
	case 0x1d:	/* an indication: the same, and it wants a word back */
		if (p[0] == 0x1d) {
			out[0] = 0x1e;
			send_pdu(g, out, 1);
		}
		if (n >= 3 && g->phase == P_READY && g->notified)
			g->notified(g, p[1] | p[2] << 8, p + 3, (unsigned)(n - 3), g->user);
		return;
	case 0x02:	/* the device asks for our packet size: the one request a client must answer */
		send_pdu(g, (const uint8_t[3]){ 0x03, first[1], first[2] }, 3);
		return;
	case 0x04: case 0x06: case 0x08: case 0x0a: case 0x0c: case 0x0e: case 0x10: case 0x12: case 0x16: case 0x18:
		/* the device looks for services here: there are none on this channel */
		out[0] = 0x01;
		out[1] = p[0];
		out[2] = n >= 3 ? p[1] : 0;
		out[3] = n >= 3 ? p[2] : 0;
		out[4] = p[0] == 0x10 || p[0] == 0x08 || p[0] == 0x04 || p[0] == 0x06 ? 0x0a : 0x06;	/* not found; not supported */
		send_pdu(g, out, 5);
		return;
	}
	if (g->phase == P_READY)
		answered(g, p, n);
	else if (g->phase >= P_MTU)
		discovered(g, p, n, p[0] == 0x01);
}

static void on_channel(struct bts *b, int fd, void *user)
{
	struct bts_gattc *g = user, **at;
	struct epoll_event ev = { .events = EPOLLIN };

	if (fd < 0 || epoll_ctl(b->ep, EPOLL_CTL_ADD, fd, &ev) < 0) {
		int e = errno;

		if (fd >= 0)
			bts_disconnect(b, fd);	/* the channel is a use of the device: that ends with it */
		for (at = &b->clients; *at && *at != g; at = &(*at)->next)
			;
		if (*at)
			*at = g->next;
		errno = e;
		g->connected(b, NULL, g->user);
		free(g);
		return;
	}
	g->fd = fd;
	g->phase = P_SETTLE;
	g->due = bts_now_ms() + SETTLE_MS;
	bts_arm(b);
}

int bts_gatt_connect(struct bts *b, const struct bts_gatt_target *t)
{
	struct bts_target ch = { .transport = BTS_GATT, .done = on_channel };
	struct bts_gattc *g;

	if (!t || !t->connected || !t->address) {
		bts_fail(EINVAL, "a GATT connection needs an address and a function for the result");
		return -1;
	}
	g = calloc(1, sizeof(*g));
	if (!g)
		return -1;
	g->b = b;
	g->fd = -1;
	g->mtu = 23;
	g->connected = t->connected;
	g->disconnected = t->disconnected;
	g->notified = t->notified;
	g->user = t->user;
	snprintf(g->address, sizeof(g->address), "%.17s", t->address);
	ch.address = t->address;
	ch.random = t->random;
	ch.security = t->security;
	ch.pair = t->pair;
	ch.user = g;
	if (bts_connect(b, &ch) < 0) {
		free(g);
		return -1;
	}
	g->next = b->clients;
	b->clients = g;
	return 0;
}

static void end(struct bts *b, struct bts_gattc *g)
{
	while (g->queue) {
		g->waiting = 1;
		finish(g, -1);
	}
	if (g->fd >= 0) {
		epoll_ctl(b->ep, EPOLL_CTL_DEL, g->fd, NULL);
		bts_disconnect(b, g->fd);	/* not close(): the channel's record in use/ goes with it */
		g->fd = -1;
	}
	if (g->phase != P_READY && !g->closed) {	/* it never got as far as the program */
		bts_fail(ECONNRESET, "the GATT connection to %s ended before its services were read", g->address);
		g->connected(b, NULL, g->user);
	} else if (!g->closed && g->disconnected)
		g->disconnected(g, g->user);
	free(g);
}

int64_t bts_gattc_due(struct bts *b)
{
	struct bts_gattc *g;
	int64_t first = 0, due;

	for (g = b->clients; g; g = g->next) {
		due = g->closed || g->gone ? bts_now_ms() : g->phase == P_READY ? (g->waiting ? g->answer_due : g->queue ? bts_now_ms() : 0) : g->due;
		if (due && (!first || due < first))
			first = due;
	}
	return first;
}

/* From bts_dispatch(). The program's functions may close a client, and start a new one. */
void bts_gattc_work(struct bts *b)
{
	static const uint8_t mtu[3] = { 0x02, ATT_MTU & 0xff, ATT_MTU >> 8 };
	struct bts_gattc *g, **at;
	int64_t now = bts_now_ms();
	uint8_t p[600];
	ssize_t n;

	for (g = b->clients; g; g = g->next) {
		if (g->fd < 0 || g->closed)
			continue;
		n = 1;
		while (!g->gone && !g->closed && (n = read(g->fd, p, sizeof(p))) != 0) {
			if (n < 0) {
				if (errno != EAGAIN && errno != EINTR)
					g->gone = 1;
				break;
			}
			packet(g, p, (size_t)n);
		}
		if (!g->gone && !g->closed && n == 0)
			g->gone = 1;
		if (g->gone || g->closed)
			continue;
		if (g->phase == P_SETTLE && now >= g->due) {
			g->phase = P_MTU;
			g->tries = 1;
			send_pdu(g, mtu, sizeof(mtu));
			g->due = now + FIRST_MS;
		} else if (g->phase == P_MTU && now >= g->due) {
			if (g->tries++ < FIRST_TRIES) {	/* lost on the way: the device has not seen it */
				send_pdu(g, mtu, sizeof(mtu));
				g->due = now + FIRST_MS;
			} else
				g->gone = 1;
		} else if (g->phase > P_MTU && g->phase < P_READY && now >= g->due)
			g->gone = 1;
		else if (g->phase == P_READY && g->waiting && now >= g->answer_due)
			g->gone = 1;	/* the protocol allows no request after one that was not answered */
		if (g->phase == P_READY)
			send_next(g);
	}
	/* the ones that are over: out of the list first, then told */
	for (at = &b->clients; (g = *at); ) {
		if (g->fd >= 0 && (g->gone || g->closed)) {
			*at = g->next;
			end(b, g);
			at = &b->clients;	/* its functions may have changed the list */
		} else
			at = &g->next;
	}
}

void bts_gattc_drop(struct bts *b)
{
	struct bts_gattc *g;

	while ((g = b->clients)) {
		b->clients = g->next;
		g->closed = 1;	/* at the leave: without a word */
		if (g->fd < 0) {	/* still connecting: channel.c gives up the attempt, and nobody is called */
			free(g);
			continue;
		}
		end(b, g);
	}
}
