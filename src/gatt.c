// SPDX-License-Identifier: BSD-2-Clause
/*
 * GATT services.
 *
 * A link has one GATT channel, so one program serves GATT for every program on the adapter.
 *
 * What a service looks like does not change while its program runs: its UUID, and for each
 * characteristic the UUID, what can be done with it and whether it needs encryption. A program
 * writes that to a file in gatt/, which is a claim. The program that serves, the holder, answers
 * every question about what there is from those files.
 *
 * The values do change, and each belongs to one program. So each program with a service has a
 * socket in peer/, and the holder connects to it and passes on: a read, a write, a device that
 * subscribes. The owner answers, and sends its notifications the same way. For the holder's own
 * services the functions are called directly.
 *
 * Who the holder is: the program that has the claim "gatt-holder", and only that program listens
 * on the GATT channel. (The kernel would let more programs listen, and would give every new
 * connection to the one that began last: so the claim comes first.) Programs with a service try
 * for the claim every two seconds.
 *
 * A holder that leaves hands its place to another program with a service: over that program's
 * peer socket it passes the listening socket and the sockets of the devices that are connected,
 * with what each has subscribed to. The devices notice nothing. A holder that crashes takes the
 * connections with it; the next holder serves the devices when they connect again.
 *
 * The table: Generic Access at handles 1 to 5 (the name and the appearance), Generic Attribute at
 * 6 to 9 (Service Changed), then each service in a block of 32 handles from 0x0100 up. The block
 * comes from the name of the service's file, so a service is found at the same handles whichever
 * program serves, and whatever other services there are.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <endian.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include "internal.h"

#define G_SVCS		16
#define G_CHRCS		8
#define G_CONNS		8
#define G_SUBS		16
#define G_LINKS		8
#define G_HOLDERS	4
#define G_ROOMS		16
#define ATT_MTU		247
#define CID_ATT		4
#define FORWARD_MS	5000	/* an owner that has not answered by then has gone: the device gets an error */
#define HOLDER_MS	2000	/* how often a program tries for the holder's place, and a holder looks for changes */
#define BLOCK		0x20	/* handles for one service */

/* A service's description, as it is in its file. UUIDs as on the air: the last byte first. */
struct g_chrc { uint8_t ulen, uuid[16], props, enc; } __attribute__((packed));
struct g_desc { uint8_t ulen, uuid[16], n; struct g_chrc c[G_CHRCS]; } __attribute__((packed));

struct g_svc {
	char owner[NAME_MAX_LEN + 1];
	unsigned seq;
	uint16_t base;
	struct g_desc d;
};

enum { K_SVC, K_DECL, K_VALUE, K_CCC, K_NAME, K_APPEARANCE, K_SC, K_SC_CCC };

struct g_attr {
	uint16_t h, end;	/* end: the last handle of its service */
	uint8_t kind, tlen, type[16];
	int8_t svc, chrc;
};

struct g_sub { char owner[NAME_MAX_LEN + 1]; uint16_t seq; uint8_t chrc; } __attribute__((packed));

struct g_conn {
	int fd;
	uint16_t mtu;
	uint8_t peer[7], sc_ccc;
	struct bts_use *use;	/* while it has subscribed to something: the link is in use */
	uint8_t restored;	/* what the device had subscribed to as a bonded one has been looked up */
	int n_subs;
	struct g_sub subs[G_SUBS];
	/* a request that was passed to its owner and waits for the answer */
	uint32_t wait_id;
	uint8_t wait_op;
	uint16_t wait_h, wait_off;
	int64_t wait_until;
	/* a write that comes in parts (Prepare Write), until the device says to carry it out */
	uint16_t prep_h, prep_len;
	uint8_t prep[512];
};

struct g_link { char name[NAME_MAX_LEN + 1]; int fd; };

/* Between holder and owner, over the owner's peer socket. */
enum { M_READ = 1, M_WRITE, M_SUBSCRIBE, M_ROOM, M_NOTIFY = 0x10, M_HANDOVER = 0x20, M_READ_RSP = 0x81, M_WRITE_RSP = 0x82 };

struct g_msg {
	uint8_t type, chrc;
	uint16_t seq;		/* which of the owner's services */
	uint32_t id;		/* of a request, back in its answer */
	uint8_t peer[7];	/* the device */
	uint8_t status;		/* in an answer: 0, or the ATT error; in a write: 1 when no answer is wanted; in a notification: 1 when it is for PEER alone */
	uint16_t len;
	uint8_t data[512];
} __attribute__((packed));
#define MSG_HEAD	offsetof(struct g_msg, data)

struct bts_gattd {
	int mine;		/* this program's services */
	unsigned seq;
	int peer_lfd, holders[G_HOLDERS];	/* our peer socket, and the holders connected to it */
	int claim, att_lfd;	/* the holder's claim and listener; -1: another program holds */
	int64_t try_at, look_at;
	struct g_conn conns[G_CONNS];
	struct g_link links[G_LINKS];
	struct g_svc svcs[G_SVCS];
	int n_svcs;
	struct g_attr *attrs;
	int n_attrs;
	uint32_t next_id, table_sum;
	/* an owner's: how long a notification to a device that subscribed may be */
	struct { uint8_t peer[7], chrc, on; uint16_t seq, room; } rooms[G_ROOMS];
};

static struct bts_item *item_of(struct bts *b, unsigned seq)
{
	struct bts_item *it;

	for (it = b->items; it; it = it->next)
		if (it->kind == BTS_GATT_SERVICE && it->gatt_seq == seq)
			return it;
	return NULL;
}

static void peer_of(const uint8_t addr[7], struct bts_peer *peer, char address[18])
{
	bts_addr_str(address, addr);
	peer->address = address;
	peer->random = addr[6] == BDADDR_LE_RANDOM;
}

static void watch(struct bts *b, int fd)
{
	struct epoll_event ev = { .events = EPOLLIN };

	epoll_ctl(b->ep, EPOLL_CTL_ADD, fd, &ev);
}

static void unwatch_close(struct bts *b, int *fd)
{
	if (*fd < 0)
		return;
	epoll_ctl(b->ep, EPOLL_CTL_DEL, *fd, NULL);
	close(*fd);
	*fd = -1;
}

/* ---- the table ---- */

static int by_base(const void *x, const void *y)
{
	return (int)((const struct g_svc *)x)->base - (int)((const struct g_svc *)y)->base;
}

static struct g_attr *attr_add(struct bts_gattd *g, unsigned h, unsigned end, int kind, unsigned type16, int svc, int chrc)
{
	struct g_attr *a = &g->attrs[g->n_attrs++];

	memset(a, 0, sizeof(*a));
	a->h = (uint16_t)h;
	a->end = (uint16_t)end;
	a->kind = (uint8_t)kind;
	a->tlen = 2;
	a->type[0] = (uint8_t)type16;
	a->type[1] = (uint8_t)(type16 >> 8);
	a->svc = (int8_t)svc;
	a->chrc = (int8_t)chrc;
	return a;
}

/* Where a service's block of handles is, from the name of its file. */
static uint16_t block_of(const char *file)
{
	uint32_t h = 2166136261u;

	for (; *file; file++)
		h = (h ^ (uint8_t)*file) * 16777619u;
	return (uint16_t)(0x0100 + (h % 0x7f0) * BLOCK);
}

unsigned bts_gatt_handle(const struct bts_item *it, unsigned chrc)
{
	char file[NAME_MAX_LEN + 16];

	if (it->kind != BTS_GATT_SERVICE)
		return 0;
	snprintf(file, sizeof(file), "%s.%u", it->b->name, it->gatt_seq);
	return block_of(file) + 2u + 3u * chrc;
}

/* Read gatt/ and build the table. 1 when it is another table than before. */
static int load_table(struct bts *b)
{
	struct bts_gattd *g = b->gatt;
	char dir[PATH_LEN], path[PATH_LEN + 300];
	struct dirent *e;
	uint32_t sum = 0;
	DIR *d;
	int i, k, fd;

	g->n_svcs = 0;
	snprintf(dir, sizeof(dir), "%s/gatt", b->run);
	d = opendir(dir);
	while (d && (e = readdir(d))) {
		struct g_svc *s = &g->svcs[g->n_svcs];
		const char *dot = strrchr(e->d_name, '.');
		ssize_t n;

		if (e->d_name[0] == '.' || !dot || dot == e->d_name || dot - e->d_name > NAME_MAX_LEN || g->n_svcs == G_SVCS)
			continue;
		snprintf(path, sizeof(path), "%s/%s", dir, e->d_name);
		fd = bts_claim_dead(path);
		if (fd >= 0) {		/* its program has gone */
			bts_claim_bury(path, fd);
			continue;
		}
		fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
		if (fd < 0)
			continue;
		memset(s, 0, sizeof(*s));
		n = read(fd, &s->d, sizeof(s->d));
		close(fd);
		if (n < 18 || s->d.n > G_CHRCS || n != 18 + (ssize_t)s->d.n * (ssize_t)sizeof(struct g_chrc) ||
		    (s->d.ulen != 2 && s->d.ulen != 16))
			continue;
		for (k = 0; k < s->d.n && (s->d.c[k].ulen == 2 || s->d.c[k].ulen == 16); k++)
			;
		if (k < s->d.n)
			continue;
		memcpy(s->owner, e->d_name, (size_t)(dot - e->d_name));
		s->seq = (unsigned)atoi(dot + 1);
		/* its block of handles, from its file's name; the next free one when two names fall together */
		s->base = block_of(e->d_name);
		for (i = 0; i < g->n_svcs; i++)
			if (g->svcs[i].base == s->base) {
				s->base = (uint16_t)(s->base + BLOCK < 0xff00 ? s->base + BLOCK : 0x0100);
				i = -1;
			}
		g->n_svcs++;
	}
	if (d)
		closedir(d);
	qsort(g->svcs, (size_t)g->n_svcs, sizeof(g->svcs[0]), by_base);

	free(g->attrs);
	g->attrs = calloc((size_t)(9 + g->n_svcs * (1 + 3 * G_CHRCS)), sizeof(*g->attrs));
	g->n_attrs = 0;
	if (!g->attrs)
		return 0;
	attr_add(g, 1, 5, K_SVC, 0x2800, -1, 0);	/* Generic Access */
	attr_add(g, 2, 5, K_DECL, 0x2803, -1, 0);
	attr_add(g, 3, 5, K_NAME, 0x2a00, -1, 0);
	attr_add(g, 4, 5, K_DECL, 0x2803, -1, 1);
	attr_add(g, 5, 5, K_APPEARANCE, 0x2a01, -1, 1);
	attr_add(g, 6, 9, K_SVC, 0x2800, -2, 0);	/* Generic Attribute */
	attr_add(g, 7, 9, K_DECL, 0x2803, -2, 0);
	attr_add(g, 8, 9, K_SC, 0x2a05, -2, 0);
	attr_add(g, 9, 9, K_SC_CCC, 0x2902, -2, 0);
	for (i = 0; i < g->n_svcs; i++) {
		const struct g_svc *s = &g->svcs[i];
		unsigned end = s->base + 3u * s->d.n;

		attr_add(g, s->base, end, K_SVC, 0x2800, i, 0);
		for (k = 0; k < s->d.n; k++) {
			struct g_attr *a;

			attr_add(g, s->base + 1u + 3u * (unsigned)k, end, K_DECL, 0x2803, i, k);
			a = attr_add(g, s->base + 2u + 3u * (unsigned)k, end, K_VALUE, 0, i, k);
			a->tlen = s->d.c[k].ulen;
			memcpy(a->type, s->d.c[k].uuid, a->tlen);
			if (s->d.c[k].props & BTS_CHRC_NOTIFY)
				attr_add(g, s->base + 3u + 3u * (unsigned)k, end, K_CCC, 0x2902, i, k);
		}
		for (k = 0; k < (int)sizeof(s->d); k++)
			sum = sum * 31 + ((const uint8_t *)&s->d)[k];
		sum = sum * 31 + s->base;
	}
	i = sum != g->table_sum;
	g->table_sum = sum;
	return i;
}

static int find(const struct bts_gattd *g, unsigned h)
{
	int i;

	for (i = 0; i < g->n_attrs; i++)
		if (g->attrs[i].h == h)
			return i;
	return -1;
}

/* ---- to the device ---- */

static void att_send(struct g_conn *c, const uint8_t *buf, size_t len)
{
	if (write(c->fd, buf, len) < 0) { /* a device that does not take it has gone, or will ask again */ }
}

static void att_error(struct g_conn *c, unsigned op, unsigned h, unsigned code)
{
	uint8_t e[5] = { 0x01, (uint8_t)op, (uint8_t)h, (uint8_t)(h >> 8), (uint8_t)code };

	att_send(c, e, 5);
}

static int encrypted(const struct g_conn *c)
{
	struct bt_security sec = { 0 };
	socklen_t len = sizeof(sec);

	return getsockopt(c->fd, SOL_BLUETOOTH, BT_SECURITY, &sec, &len) == 0 && sec.level >= 2;
}

static struct g_sub *sub_find(struct g_conn *c, const struct g_svc *s, int chrc)
{
	int i;

	for (i = 0; i < c->n_subs; i++)
		if (c->subs[i].seq == s->seq && c->subs[i].chrc == chrc && !strcmp(c->subs[i].owner, s->owner))
			return &c->subs[i];
	return NULL;
}

/* A value that is known here: its length, or minus the ATT error; -1000 for a value that its owner has. */
static int static_value(struct bts_gattd *g, struct g_conn *c, int i, uint8_t *out)
{
	const struct g_attr *a = &g->attrs[i];
	const struct g_svc *s = a->svc >= 0 ? &g->svcs[a->svc] : NULL;

	switch (a->kind) {
	case K_SVC:
		if (s) {
			memcpy(out, s->d.uuid, s->d.ulen);
			return s->d.ulen;
		}
		out[0] = a->svc == -1 ? 0x00 : 0x01;
		out[1] = 0x18;
		return 2;
	case K_DECL: {	/* properties, the value's handle, its type */
		const struct g_attr *v = &g->attrs[i + 1];

		out[0] = s ? s->d.c[a->chrc].props : a->svc == -2 ? 0x20 : 0x02;
		out[1] = (uint8_t)v->h;
		out[2] = (uint8_t)(v->h >> 8);
		memcpy(out + 3, v->type, v->tlen);
		return 3 + v->tlen;
	}
	case K_NAME:
		if (gethostname((char *)out, 64) < 0)
			return 0;
		out[63] = 0;
		return (int)strlen((char *)out);
	case K_APPEARANCE:
		out[0] = out[1] = 0;
		return 2;
	case K_SC:
		return -0x02;	/* indicated, not read */
	case K_SC_CCC:
		out[0] = c->sc_ccc;
		out[1] = 0;
		return 2;
	case K_CCC:
		out[0] = sub_find(c, s, a->chrc) ? 1 : 0;
		out[1] = 0;
		return 2;
	default:
		if (!(s->d.c[a->chrc].props & BTS_CHRC_READ))
			return -0x02;
		if (s->d.c[a->chrc].enc && !encrypted(c))
			return -0x0f;
		return -1000;
	}
}

/* ---- between holder and owner ---- */

static int msg_send(int fd, const struct g_msg *m)
{
	return send(fd, m, MSG_HEAD + m->len, MSG_NOSIGNAL | MSG_DONTWAIT) < 0 ? -1 : 0;
}

/* The holder's connection to the peer socket of the program NAME, made when first needed. */
static int link_to(struct bts *b, const char *name)
{
	struct bts_gattd *g = b->gatt;
	struct sockaddr_un a = { .sun_family = AF_UNIX };
	int i, free_at = -1, fd;

	for (i = 0; i < G_LINKS; i++) {
		if (g->links[i].fd >= 0 && !strcmp(g->links[i].name, name))
			return g->links[i].fd;
		if (g->links[i].fd < 0 && free_at < 0)
			free_at = i;
	}
	if (free_at < 0 || snprintf(a.sun_path, sizeof(a.sun_path), "%s/peer/%s", b->run, name) >= (int)sizeof(a.sun_path))
		return -1;
	fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
	if (fd < 0)
		return -1;
	if (connect(fd, (struct sockaddr *)&a, sizeof(a)) < 0) {
		close(fd);
		return -1;
	}
	fcntl(fd, F_SETFL, O_NONBLOCK);
	snprintf(g->links[free_at].name, sizeof(g->links[free_at].name), "%s", name);
	g->links[free_at].fd = fd;
	watch(b, fd);
	return fd;
}

/* An owner keeps how long a notification to each subscribed device may be: the holder says it with the subscription. */
static void room_set(struct bts_gattd *g, const struct g_msg *m)
{
	int i, at = -1, on = m->len && m->data[0];

	for (i = 0; i < G_ROOMS; i++) {
		if (g->rooms[i].on && g->rooms[i].seq == m->seq && g->rooms[i].chrc == m->chrc && !memcmp(g->rooms[i].peer, m->peer, 6)) {
			at = i;
			break;
		}
		if (!g->rooms[i].on && at < 0)
			at = i;
	}
	if (at < 0)
		return;
	g->rooms[at].on = (uint8_t)on;
	g->rooms[at].seq = m->seq;
	g->rooms[at].chrc = m->chrc;
	memcpy(g->rooms[at].peer, m->peer, 7);
	g->rooms[at].room = m->len >= 3 ? (uint16_t)(m->data[1] | m->data[2] << 8) : 20;
}

static unsigned room_of(const struct bts_item *it, unsigned chrc, const struct bts_peer *peer)
{
	const struct bts_gattd *g = it->b->gatt;
	uint8_t addr[6];
	int i;

	if (!g || !peer || bts_addr_parse(peer->address, addr) < 0)
		return 0;
	for (i = 0; i < G_ROOMS; i++)
		if (g->rooms[i].on && g->rooms[i].seq == it->gatt_seq && g->rooms[i].chrc == chrc && !memcmp(g->rooms[i].peer, addr, 6))
			return g->rooms[i].room;
	return 0;
}

unsigned bts_notify_room(const struct bts_item *it, unsigned chrc, const struct bts_peer *peer)
{
	return it->kind == BTS_GATT_SERVICE ? room_of(it, chrc, peer) : 0;
}

/* An owner's own handling of a read, a write, a subscription: called directly for the holder's own services. */
static void serve(struct bts *b, const struct g_msg *m, struct g_msg *rsp)
{
	struct bts_item *it = item_of(b, m->seq);
	struct bts_peer peer;
	char address[18];
	int n;

	peer_of(m->peer, &peer, address);
	memcpy(rsp, m, MSG_HEAD);
	rsp->len = 0;
	rsp->status = 0x0e;	/* unlikely error: there is no such service here any more */
	switch (m->type) {
	case M_READ:
		rsp->type = M_READ_RSP;
		if (!it)
			break;
		n = it->g_read ? it->g_read(it, m->chrc, &peer, rsp->data, it->user) : -1;
		rsp->status = n < 0 || n > (int)sizeof(rsp->data) ? 0x02 : 0;	/* read not permitted */
		rsp->len = rsp->status ? 0 : (uint16_t)n;
		break;
	case M_WRITE:
		rsp->type = M_WRITE_RSP;
		if (!it)
			break;
		n = it->g_write ? it->g_write(it, m->chrc, &peer, m->data, m->len, it->user) : -1;
		rsp->status = n < 0 ? 0x03 : 0;		/* write not permitted */
		break;
	case M_ROOM:	/* the device and the holder have agreed on another packet size */
		rsp->type = 0;
		for (n = 0; n < G_ROOMS && m->len >= 2; n++)
			if (b->gatt->rooms[n].on && !memcmp(b->gatt->rooms[n].peer, m->peer, 6))
				b->gatt->rooms[n].room = (uint16_t)(m->data[0] | m->data[1] << 8);
		break;
	case M_SUBSCRIBE:
		rsp->type = 0;
		room_set(b->gatt, m);
		if (it && it->g_subscribed)
			it->g_subscribed(it, m->chrc, &peer, m->len && m->data[0], it->user);
		break;
	}
}

static void answer_device(struct bts *b, const struct g_msg *rsp);

/* Pass a request to the service's owner. 0 when an answer will come (or none is wanted), -1 when the owner is not there. */
static int forward(struct bts *b, const struct g_svc *s, struct g_msg *m)
{
	struct g_msg rsp;
	int fd, quiet = m->type == M_SUBSCRIBE || m->type == M_ROOM || (m->type == M_WRITE && m->status);

	m->seq = (uint16_t)s->seq;
	if (!strcmp(s->owner, b->name)) {	/* our own */
		serve(b, m, &rsp);
		if (!quiet && b->gatt)
			answer_device(b, &rsp);
		return 0;
	}
	fd = link_to(b, s->owner);
	return fd < 0 || msg_send(fd, m) < 0 ? -1 : 0;
}

/* ---- the device's requests ---- */

static struct g_conn *waiting(struct bts_gattd *g, uint32_t id)
{
	int i;

	for (i = 0; i < G_CONNS; i++)
		if (g->conns[i].fd >= 0 && g->conns[i].wait_id == id)
			return &g->conns[i];
	return NULL;
}

/* The owner's answer to a request that a device made. */
static void answer_device(struct bts *b, const struct g_msg *rsp)
{
	struct g_conn *c = waiting(b->gatt, rsp->id);
	uint8_t out[ATT_MTU];
	unsigned len, off, room;

	if (!c || !rsp->id)
		return;
	c->wait_id = 0;
	if (rsp->status) {
		att_error(c, c->wait_op, c->wait_h, rsp->status);
		return;
	}
	if (rsp->type == M_WRITE_RSP) {
		out[0] = (uint8_t)(c->wait_op == 0x18 ? 0x19 : 0x13);
		att_send(c, out, 1);
		return;
	}
	off = c->wait_off;
	if (off > rsp->len) {
		att_error(c, c->wait_op, c->wait_h, 0x07);	/* invalid offset */
		return;
	}
	if (c->wait_op == 0x08) {	/* Read By Type: one handle and its value */
		room = c->mtu - 4u;
		len = rsp->len > room ? room : rsp->len;
		out[0] = 0x09;
		out[1] = (uint8_t)(2 + len);
		out[2] = (uint8_t)c->wait_h;
		out[3] = (uint8_t)(c->wait_h >> 8);
		memcpy(out + 4, rsp->data, len);
		att_send(c, out, 4 + len);
		return;
	}
	room = c->mtu - 1u;
	len = rsp->len - off > room ? room : rsp->len - off;
	out[0] = (uint8_t)(c->wait_op + 1);
	memcpy(out + 1, rsp->data + off, len);
	att_send(c, out, 1 + len);
}

/* Ask the owner for a value; the answer goes to the device when it comes. */
static void ask(struct bts *b, struct g_conn *c, const struct g_attr *a, unsigned op, unsigned off)
{
	struct bts_gattd *g = b->gatt;
	struct g_msg m = { .type = M_READ, .chrc = (uint8_t)a->chrc };

	if (!++g->next_id)
		g->next_id = 1;
	m.id = g->next_id;
	memcpy(m.peer, c->peer, 7);
	c->wait_id = m.id;
	c->wait_op = (uint8_t)op;
	c->wait_h = a->h;
	c->wait_off = (uint16_t)off;
	c->wait_until = bts_now_ms() + FORWARD_MS;
	if (forward(b, &g->svcs[a->svc], &m) < 0 && b->gatt && c->wait_id == m.id) {
		c->wait_id = 0;
		att_error(c, op, a->h, 0x0e);
	}
}

/* A device that has subscribed to something is being used, whichever program's the service is. */
static void in_use(struct bts *b, struct g_conn *c)
{
	if (c->n_subs && c->fd >= 0 && !c->use)
		c->use = bts_use_add(b, c->peer, -1);
	else if ((!c->n_subs || c->fd < 0) && c->use) {
		bts_use_end(c->use, 0);
		c->use = NULL;
	}
}

static void subscribe(struct bts *b, struct g_conn *c, const struct g_attr *a, int on)
{
	struct bts_gattd *g = b->gatt;
	const struct g_svc *s = &g->svcs[a->svc];
	struct g_sub *sub = sub_find(c, s, a->chrc);
	struct g_msg m = { .type = M_SUBSCRIBE, .chrc = (uint8_t)a->chrc, .len = 3 };

	if (!!sub == !!on)
		return;
	m.data[1] = (uint8_t)(c->mtu - 3u);
	m.data[2] = (uint8_t)((c->mtu - 3u) >> 8);
	if (on) {
		if (c->n_subs == G_SUBS)
			return;
		sub = &c->subs[c->n_subs++];
		memset(sub, 0, sizeof(*sub));
		snprintf(sub->owner, sizeof(sub->owner), "%s", s->owner);
		sub->seq = (uint16_t)s->seq;
		sub->chrc = (uint8_t)a->chrc;
	} else
		*sub = c->subs[--c->n_subs];
	in_use(b, c);
	m.data[0] = (uint8_t)!!on;
	memcpy(m.peer, c->peer, 7);
	forward(b, s, &m);
}

/* What a bonded device last saw of the table, in its key directory: through the helper when this program is not root. */
static int seen_get(struct bts *b, const struct g_conn *c)
{
	char device[18];
	int sum = -1;

	bts_addr_str(device, c->peer);
	if (!b->helped)
		return bts_seen_get(b->key_dir, b->addr_s, device);
	return bts_helper_ask("seen", b->index, device, NULL, 0, &sum) == 0 ? sum : -1;
}

static void seen_put(struct bts *b, const struct g_conn *c, int sum)
{
	char device[18];
	int r;

	bts_addr_str(device, c->peer);
	if (!b->helped)
		bts_seen_put(b->key_dir, b->addr_s, device, sum);
	else
		bts_helper_ask("see", b->index, device, &sum, sizeof(sum), &r);
}

static void att_pdu(struct bts *b, struct g_conn *c, const uint8_t *p, ssize_t n)
{
	struct bts_gattd *g = b->gatt;
	uint8_t rsp[ATT_MTU], v[80];
	unsigned start = n >= 3 ? (unsigned)(p[1] | p[2] << 8) : 0, end = n >= 5 ? (unsigned)(p[3] | p[4] << 8) : 0;
	int i, len = 0, size = 0, vl, at = find(g, start);
	const struct g_attr *a;

	/*
	 * A packet longer than was agreed on. The kernel passes what the channel takes, 672 bytes,
	 * whatever ATT's own size is, and the answers below are made in RSP: a Prepare Write is
	 * answered with the packet itself.
	 */
	if (n > c->mtu) {
		if (!(p[0] & 0x40) && p[0] != 0x1e)
			att_error(c, p[0], start, 0x04);	/* invalid PDU */
		return;
	}
	if (c->wait_id && !(p[0] & 0x40) && p[0] != 0x1e)
		return;		/* a second request before the first was answered: not ATT */
	switch (p[0]) {
	case 0x02:	/* Exchange MTU */
		c->mtu = (uint16_t)(start < 23 ? 23 : start > ATT_MTU ? ATT_MTU : start);
		rsp[0] = 0x03;
		rsp[1] = ATT_MTU & 0xff;
		rsp[2] = ATT_MTU >> 8;
		att_send(c, rsp, 3);
		for (i = 0; i < c->n_subs && b->gatt; i++) {	/* the owners of what it subscribed to hear the new size */
			struct g_msg m = { .type = M_ROOM, .chrc = c->subs[i].chrc, .len = 2 };
			int k;

			m.data[0] = (uint8_t)(c->mtu - 3u);
			m.data[1] = (uint8_t)((c->mtu - 3u) >> 8);
			memcpy(m.peer, c->peer, 7);
			for (k = 0; k < g->n_svcs; k++)
				if (g->svcs[k].seq == c->subs[i].seq && !strcmp(g->svcs[k].owner, c->subs[i].owner)) {
					forward(b, &g->svcs[k], &m);
					break;
				}
		}
		return;
	case 0x10:	/* Read By Group Type: the primary services */
		if (n != 7 || p[5] != 0x00 || p[6] != 0x28) {
			att_error(c, p[0], start, 0x10);
			return;
		}
		rsp[0] = 0x11;
		len = 2;
		for (i = 0; i < g->n_attrs; i++) {
			a = &g->attrs[i];
			if (a->h < start || a->h > end || a->kind != K_SVC)
				continue;
			vl = static_value(g, c, i, v);
			if ((size && size != vl) || len + 4 + vl > c->mtu)
				break;
			size = vl;
			rsp[len] = (uint8_t)a->h;
			rsp[len + 1] = (uint8_t)(a->h >> 8);
			rsp[len + 2] = (uint8_t)a->end;
			rsp[len + 3] = (uint8_t)(a->end >> 8);
			memcpy(rsp + len + 4, v, (size_t)vl);
			len += 4 + vl;
		}
		rsp[1] = (uint8_t)(4 + size);
		break;
	case 0x08:	/* Read By Type: the characteristics, or a value by its type */
		rsp[0] = 0x09;
		len = 2;
		for (i = 0; i < g->n_attrs; i++) {
			a = &g->attrs[i];
			if (a->h < start || a->h > end || a->tlen != n - 5 || memcmp(a->type, p + 5, a->tlen))
				continue;
			vl = static_value(g, c, i, v);
			if (vl == -1000 && !size) {	/* its owner has it: that one value is the answer */
				ask(b, c, a, 0x08, 0);
				return;
			}
			if (vl < 0 && !size) {
				att_error(c, p[0], a->h, (unsigned)-vl);
				return;
			}
			if (vl > c->mtu - 4)
				vl = c->mtu - 4;
			if (vl < 0 || (size && size != vl) || len + 2 + vl > c->mtu)
				break;
			size = vl;
			rsp[len] = (uint8_t)a->h;
			rsp[len + 1] = (uint8_t)(a->h >> 8);
			memcpy(rsp + len + 2, v, (size_t)vl);
			len += 2 + vl;
		}
		rsp[1] = (uint8_t)(2 + size);
		break;
	case 0x04:	/* Find Information: handles and their types */
		rsp[0] = 0x05;
		len = 2;
		for (i = 0; i < g->n_attrs; i++) {
			a = &g->attrs[i];
			if (a->h < start || a->h > end)
				continue;
			if ((size && size != a->tlen) || len + 2 + a->tlen > c->mtu)
				break;
			size = a->tlen;
			rsp[len] = (uint8_t)a->h;
			rsp[len + 1] = (uint8_t)(a->h >> 8);
			memcpy(rsp + len + 2, a->type, a->tlen);
			len += 2 + a->tlen;
		}
		rsp[1] = size == 2 ? 1 : 2;
		break;
	case 0x0a:	/* Read */
	case 0x0c: {	/* Read Blob: from an offset */
		int off = p[0] == 0x0c && n >= 5 ? (int)end : 0;

		vl = at < 0 ? -0x01 : static_value(g, c, at, v);
		if (vl == -1000) {
			ask(b, c, &g->attrs[at], p[0], (unsigned)off);
			return;
		}
		if (vl >= 0 && off > vl)
			vl = -0x07;
		if (vl < 0) {
			att_error(c, p[0], start, (unsigned)-vl);
			return;
		}
		vl = vl - off > c->mtu - 1 ? c->mtu - 1 : vl - off;
		rsp[0] = (uint8_t)(p[0] + 1);
		memcpy(rsp + 1, v + off, (size_t)vl);
		len = 1 + vl;
		size = 1;
		break;
	}
	case 0x12:	/* Write Request */
	case 0x52: {	/* Write Command: no answer */
		const struct g_svc *s;
		struct g_msg m = { .type = M_WRITE };

		a = at < 0 ? NULL : &g->attrs[at];
		vl = !a ? 0x01 : a->kind != K_VALUE && a->kind != K_CCC && a->kind != K_SC_CCC ? 0x03 : 0;
		s = a && a->svc >= 0 ? &g->svcs[a->svc] : NULL;
		if (!vl && a->kind == K_VALUE && !(s->d.c[a->chrc].props & (p[0] == 0x12 ? BTS_CHRC_WRITE : BTS_CHRC_WRITE_NO_ANSWER)))
			vl = 0x03;
		else if (!vl && s && s->d.c[a->chrc].enc && !encrypted(c))
			vl = 0x0f;	/* insufficient encryption: the device pairs, or encrypts */
		else if (!vl && a->kind != K_VALUE && n < 4)
			vl = 0x0d;
		if (vl) {
			if (p[0] == 0x12)
				att_error(c, p[0], start, (unsigned)vl);
			return;
		}
		if (a->kind == K_SC_CCC) {
			c->sc_ccc = p[3];
			c->restored = 1;
			if (encrypted(c))	/* a bonded device's wish is kept with its bond */
				seen_put(b, c, c->sc_ccc & 2 ? (int)(g->table_sum & 0x7fffffff) : -1);
		}
		else if (a->kind == K_CCC)
			subscribe(b, c, a, p[3] & 1);
		else {
			if (n - 3 > (ssize_t)sizeof(m.data)) {
				if (p[0] == 0x12)
					att_error(c, p[0], start, 0x0d);
				return;
			}
			m.chrc = (uint8_t)a->chrc;
			m.len = (uint16_t)(n - 3);
			memcpy(m.data, p + 3, m.len);
			memcpy(m.peer, c->peer, 7);
			if (p[0] == 0x52) {
				m.status = 1;
				forward(b, s, &m);
				return;
			}
			if (!++g->next_id)
				g->next_id = 1;
			m.id = g->next_id;
			c->wait_id = m.id;
			c->wait_op = p[0];
			c->wait_h = a->h;
			c->wait_until = bts_now_ms() + FORWARD_MS;
			if (forward(b, s, &m) < 0 && b->gatt && c->wait_id == m.id) {
				c->wait_id = 0;
				att_error(c, p[0], start, 0x0e);
			}
			return;
		}
		if (p[0] == 0x52)
			return;
		rsp[0] = 0x13;
		len = 1;
		size = 1;
		break;
	}
	case 0x1d:	/* an indication of the device's own: confirm it */
		rsp[0] = 0x1e;
		att_send(c, rsp, 1);
		return;
	case 0x1e:	/* a confirmation */
		return;
	case 0x16: {	/* Prepare Write: a part of a value that is longer than a packet, with its place in it */
		const struct g_svc *s;
		unsigned off = n >= 5 ? (unsigned)(p[3] | p[4] << 8) : 0;

		a = at < 0 ? NULL : &g->attrs[at];
		s = a && a->svc >= 0 ? &g->svcs[a->svc] : NULL;
		vl = n < 5 ? 0x04 : !a ? 0x01 : a->kind != K_VALUE || !(s->d.c[a->chrc].props & BTS_CHRC_WRITE) ? 0x03 :
		     s->d.c[a->chrc].enc && !encrypted(c) ? 0x0f : c->prep_len && c->prep_h != a->h ? 0x09 :
		     off != c->prep_len ? 0x07 : off + (unsigned)(n - 5) > sizeof(c->prep) ? 0x0d : 0;
		if (vl) {
			att_error(c, p[0], start, (unsigned)vl);
			return;
		}
		c->prep_h = a->h;
		memcpy(c->prep + off, p + 5, (size_t)(n - 5));
		c->prep_len = (uint16_t)(off + (unsigned)(n - 5));
		memcpy(rsp, p, (size_t)n);	/* the answer is the part, back */
		rsp[0] = 0x17;
		att_send(c, rsp, (size_t)n);
		return;
	}
	case 0x18: {	/* Execute Write: carry out what was prepared, or drop it */
		struct g_msg m = { .type = M_WRITE };
		int had = c->prep_len, h = find(g, c->prep_h);

		c->prep_len = 0;
		if (n < 2 || !(p[1] & 1) || !had || h < 0 || g->attrs[h].kind != K_VALUE) {
			rsp[0] = 0x19;
			att_send(c, rsp, 1);
			return;
		}
		a = &g->attrs[h];
		m.chrc = (uint8_t)a->chrc;
		m.len = (uint16_t)had;
		memcpy(m.data, c->prep, (size_t)had);
		memcpy(m.peer, c->peer, 7);
		if (!++g->next_id)
			g->next_id = 1;
		m.id = g->next_id;
		c->wait_id = m.id;
		c->wait_op = p[0];
		c->wait_h = a->h;
		c->wait_until = bts_now_ms() + FORWARD_MS;
		if (forward(b, &g->svcs[a->svc], &m) < 0 && b->gatt && c->wait_id == m.id) {
			c->wait_id = 0;
			att_error(c, p[0], a->h, 0x0e);
		}
		return;
	}
	default:
		if (!(p[0] & 0x40))
			att_error(c, p[0], start, 0x06);	/* request not supported */
		return;
	}
	if (!size) {
		att_error(c, p[0], start, 0x0a);	/* nothing of the kind in that range */
		return;
	}
	att_send(c, rsp, (size_t)len);
}

/* A value for the devices that subscribed to it. */
static void notify_devices(struct bts_gattd *g, const char *owner, unsigned seq, unsigned chrc, const uint8_t *data, unsigned len,
			   const uint8_t *only)
{
	uint8_t out[ATT_MTU];
	int i, k;

	for (k = 0; k < g->n_svcs && (g->svcs[k].seq != seq || strcmp(g->svcs[k].owner, owner)); k++)
		;
	if (k == g->n_svcs || chrc >= g->svcs[k].d.n)
		return;
	out[0] = 0x1b;
	out[1] = (uint8_t)(g->svcs[k].base + 2u + 3u * chrc);
	out[2] = (uint8_t)((g->svcs[k].base + 2u + 3u * chrc) >> 8);
	for (i = 0; i < G_CONNS; i++) {
		struct g_conn *c = &g->conns[i];
		unsigned room;

		if (c->fd < 0 || !sub_find(c, &g->svcs[k], (int)chrc) || (only && memcmp(c->peer, only, 6)))
			continue;
		room = c->mtu - 3u;
		memcpy(out + 3, data, len > room ? room : len);
		att_send(c, out, 3 + (len > room ? room : len));
	}
}

static int notify(struct bts_item *it, unsigned chrc, const uint8_t *only, const void *data, unsigned len);

int bts_notify(struct bts_item *it, unsigned chrc, const void *data, unsigned len)
{
	return notify(it, chrc, NULL, data, len);
}

int bts_notify_to(struct bts_item *it, unsigned chrc, const struct bts_peer *peer, const void *data, unsigned len)
{
	unsigned room = it->kind == BTS_GATT_SERVICE ? room_of(it, chrc, peer) : 0;
	uint8_t addr[7] = { 0 };

	if (!room) {
		bts_fail(ENOTCONN, "the device has not subscribed to this characteristic");
		return -1;
	}
	if (len > room) {
		bts_fail(EMSGSIZE, "a notification to this device holds %u bytes", room);
		return -1;
	}
	bts_addr_parse(peer->address, addr);
	return notify(it, chrc, addr, data, len);
}

static int notify(struct bts_item *it, unsigned chrc, const uint8_t *only, const void *data, unsigned len)
{
	struct bts *b = it->b;
	struct bts_gattd *g = b->gatt;
	struct g_msg m = { .type = M_NOTIFY, .chrc = (uint8_t)chrc, .seq = (uint16_t)it->gatt_seq };
	int i;

	if (it->kind != BTS_GATT_SERVICE || !g || len > sizeof(m.data)) {
		bts_fail(EINVAL, "a notification: of a GATT service, at most 512 bytes");
		return -1;
	}
	if (g->claim >= 0) {
		notify_devices(g, b->name, it->gatt_seq, chrc, data, len, only);
		return 0;
	}
	if (only) {
		m.status = 1;
		memcpy(m.peer, only, 6);
	}
	m.len = (uint16_t)len;
	memcpy(m.data, data, len);
	for (i = 0; i < G_HOLDERS; i++)
		if (g->holders[i] >= 0)
			msg_send(g->holders[i], &m);
	return 0;
}

/* ---- the holder's place ---- */

static void conn_close(struct bts *b, struct g_conn *c)
{
	const struct g_svc *s;
	int i, k;

	/* its subscriptions end with it: the owners are told */
	for (i = c->n_subs - 1; i >= 0 && b->gatt; i--) {
		struct g_msg m = { .type = M_SUBSCRIBE, .chrc = c->subs[i].chrc, .len = 1 };

		for (k = 0; k < b->gatt->n_svcs; k++) {
			s = &b->gatt->svcs[k];
			if (s->seq == c->subs[i].seq && !strcmp(s->owner, c->subs[i].owner)) {
				memcpy(m.peer, c->peer, 7);
				forward(b, s, &m);
				break;
			}
		}
	}
	c->n_subs = 0;
	c->wait_id = 0;
	in_use(b, c);
	unwatch_close(b, &c->fd);
}

static int att_listen(struct bts *b)
{
	struct sockaddr_l2 a = { .l2_family = AF_BLUETOOTH, .l2_cid = htole16(CID_ATT), .l2_bdaddr_type = BDADDR_LE_PUBLIC };
	int fd = socket(AF_BLUETOOTH, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, BTPROTO_L2CAP);

	if (fd < 0)
		return -1;
	memcpy(a.l2_bdaddr, b->addr, 6);
	if (bind(fd, (struct sockaddr *)&a, sizeof(a)) < 0 || listen(fd, 4) < 0) {
		close(fd);
		return -1;
	}
	return fd;
}

/* Tell the devices that want to know that the table has changed, from the first service's handle on. */
static const uint8_t sc_ind[7] = { 0x1d, 0x08, 0x00, 0x00, 0x01, 0xff, 0xff };

static void service_changed(struct bts *b)
{
	struct bts_gattd *g = b->gatt;
	int i;

	for (i = 0; i < G_CONNS; i++)
		if (g->conns[i].fd >= 0 && (g->conns[i].sc_ccc & 2)) {
			att_send(&g->conns[i], sc_ind, sizeof(sc_ind));
			if (encrypted(&g->conns[i]))
				seen_put(b, &g->conns[i], (int)(g->table_sum & 0x7fffffff));
		}
}

/*
 * A bonded device keeps the handles it found, and does not look again when it comes back. Its
 * wish to be told of changes is kept with its bond, with the table as it last saw it: when the
 * table is another now, it is told. A device is known to be the bonded one once its link is
 * encrypted. It is told only of a real difference: an indication that says nothing makes Windows
 * drop what it was doing.
 */
static void restore(struct bts *b, struct g_conn *c)
{
	int sum = seen_get(b, c), now = (int)(b->gatt->table_sum & 0x7fffffff);

	c->restored = 1;
	if (sum < 0)
		return;
	c->sc_ccc |= 2;
	if (sum != now) {
		att_send(c, sc_ind, sizeof(sc_ind));
		seen_put(b, c, now);
	}
}

static void resign(struct bts *b, int hand_over);

static void holder_work(struct bts *b, int64_t now)
{
	struct bts_gattd *g = b->gatt;
	int i, fd;

	if (now >= g->look_at) {	/* services come and go */
		g->look_at = now + HOLDER_MS;
		if (load_table(b))
			service_changed(b);
	}
	while ((fd = accept4(g->att_lfd, NULL, NULL, SOCK_CLOEXEC | SOCK_NONBLOCK)) >= 0) {
		struct sockaddr_l2 a;
		socklen_t len = sizeof(a);
		struct g_conn *c = NULL;

		for (i = 0; i < G_CONNS && !c; i++)
			if (g->conns[i].fd < 0)
				c = &g->conns[i];
		memset(&a, 0, sizeof(a));
		if (!c || getpeername(fd, (struct sockaddr *)&a, &len) < 0) {
			close(fd);
			continue;
		}
		memset(c, 0, sizeof(*c));
		c->fd = fd;
		c->mtu = 23;
		memcpy(c->peer, a.l2_bdaddr, 6);
		c->peer[6] = a.l2_bdaddr_type;
		watch(b, fd);
		if (load_table(b))
			service_changed(b);
	}
	for (i = 0; i < G_CONNS && b->gatt; i++) {
		struct g_conn *c = &g->conns[i];
		uint8_t p[600];
		ssize_t n = 1;

		if (c->fd < 0)
			continue;
		while (b->gatt && c->fd >= 0 && (n = read(c->fd, p, sizeof(p))) > 0)
			att_pdu(b, c, p, n);
		if (!b->gatt)
			return;
		if (c->fd >= 0 && (n == 0 || (n < 0 && errno != EAGAIN && errno != EINTR))) {
			conn_close(b, c);
			continue;
		}
		if (c->fd >= 0 && !c->restored && encrypted(c))
			restore(b, c);
		if (c->fd >= 0 && c->wait_id && now >= c->wait_until) {	/* its owner did not answer */
			c->wait_id = 0;
			att_error(c, c->wait_op, c->wait_h, 0x0e);
		}
	}
	/* what the owners send: answers, and notifications */
	for (i = 0; i < G_LINKS && b->gatt; i++) {
		struct g_msg m;
		ssize_t n;

		if (g->links[i].fd < 0)
			continue;
		while ((n = recv(g->links[i].fd, &m, sizeof(m), MSG_DONTWAIT)) >= (ssize_t)MSG_HEAD) {
			if (m.len > sizeof(m.data) || n != (ssize_t)(MSG_HEAD + m.len))
				continue;
			if (m.type == M_READ_RSP || m.type == M_WRITE_RSP)
				answer_device(b, &m);
			else if (m.type == M_NOTIFY)
				notify_devices(g, g->links[i].name, m.seq, m.chrc, m.data, m.len, m.status ? m.peer : NULL);
		}
		if (n == 0 || (n < 0 && errno != EAGAIN && errno != EINTR))
			unwatch_close(b, &g->links[i].fd);	/* the owner has gone: its services go at the next look */
	}
}

/* ---- handing the holder's place over ---- */

struct g_handed { uint16_t mtu; uint8_t peer[7], sc_ccc, n_subs; struct g_sub subs[G_SUBS]; } __attribute__((packed));

/* Give up the holder's place. With HAND_OVER, to another program that has a service, with the connections. */
static void resign(struct bts *b, int hand_over)
{
	struct bts_gattd *g = b->gatt;
	struct { uint8_t type, n; struct g_handed c[G_CONNS]; } __attribute__((packed)) m = { .type = M_HANDOVER };
	union { struct cmsghdr h; char buf[CMSG_SPACE(sizeof(int) * (1 + G_CONNS))]; } cm;
	int fds[1 + G_CONNS], n_fds = 1, i, to = -1;
	struct iovec iov = { &m, 0 };
	struct msghdr mh = { .msg_iov = &iov, .msg_iovlen = 1 };

	if (g->claim < 0)
		return;
	load_table(b);
	for (i = 0; hand_over && i < g->n_svcs && to < 0; i++)
		if (strcmp(g->svcs[i].owner, b->name))
			to = link_to(b, g->svcs[i].owner);
	fds[0] = g->att_lfd;
	for (i = 0; i < G_CONNS; i++) {
		struct g_conn *c = &g->conns[i];
		struct g_handed *h = &m.c[m.n];

		if (c->fd < 0)
			continue;
		h->mtu = c->mtu;
		memcpy(h->peer, c->peer, 7);
		h->sc_ccc = c->sc_ccc;
		h->n_subs = (uint8_t)c->n_subs;
		memcpy(h->subs, c->subs, sizeof(h->subs));
		fds[n_fds++] = c->fd;
		m.n++;
	}
	/* the claim first: the other program takes it when the sockets arrive */
	bts_release(b->run, "gatt-holder", g->claim);
	g->claim = -1;
	if (to >= 0) {
		iov.iov_len = 2 + (size_t)m.n * sizeof(struct g_handed);
		memset(&cm, 0, sizeof(cm));
		cm.h.cmsg_level = SOL_SOCKET;
		cm.h.cmsg_type = SCM_RIGHTS;
		cm.h.cmsg_len = CMSG_LEN(sizeof(int) * (size_t)n_fds);
		memcpy(CMSG_DATA(&cm.h), fds, sizeof(int) * (size_t)n_fds);
		mh.msg_control = cm.buf;
		mh.msg_controllen = CMSG_SPACE(sizeof(int) * (size_t)n_fds);
		if (sendmsg(to, &mh, MSG_NOSIGNAL) < 0) { /* then the devices connect again, to whoever holds next */ }
	}
	for (i = 0; i < G_CONNS; i++) {
		g->conns[i].n_subs = 0;
		in_use(b, &g->conns[i]);
		unwatch_close(b, &g->conns[i].fd);
	}
	unwatch_close(b, &g->att_lfd);
	for (i = 0; i < G_LINKS; i++)
		unwatch_close(b, &g->links[i].fd);
	g->try_at = bts_now_ms() + HOLDER_MS;
}

/* The holder's place, handed to us with its sockets. */
static void adopt(struct bts *b, const uint8_t *p, size_t n, const int *fds, int n_fds)
{
	struct bts_gattd *g = b->gatt;
	int i, tries;

	for (tries = 0; g->claim < 0 && tries < 20; tries++) {	/* the one who hands over lets go of it just before */
		g->claim = bts_claim(b->run, "gatt-holder", b->name);
		if (g->claim < 0)
			usleep(10000);
	}
	if (g->claim < 0 || n_fds < 1 || n < 2 || g->att_lfd >= 0 || p[1] != n_fds - 1 ||
	    n != 2 + (size_t)p[1] * sizeof(struct g_handed)) {
		for (i = 0; i < n_fds; i++)
			close(fds[i]);
		return;
	}
	g->att_lfd = fds[0];
	fcntl(g->att_lfd, F_SETFL, O_NONBLOCK);
	watch(b, g->att_lfd);
	for (i = 0; i < p[1] && i < G_CONNS; i++) {
		struct g_handed h;
		struct g_conn *c = &g->conns[i];

		memcpy(&h, p + 2 + (size_t)i * sizeof(h), sizeof(h));
		memset(c, 0, sizeof(*c));
		c->fd = fds[1 + i];
		fcntl(c->fd, F_SETFL, O_NONBLOCK);
		c->mtu = h.mtu < 23 || h.mtu > ATT_MTU ? 23 : h.mtu;
		memcpy(c->peer, h.peer, 7);
		c->sc_ccc = h.sc_ccc;
		c->restored = 1;	/* by the holder before us */
		c->n_subs = h.n_subs > G_SUBS ? G_SUBS : h.n_subs;
		memcpy(c->subs, h.subs, sizeof(c->subs));
		in_use(b, c);
		watch(b, c->fd);
	}
	load_table(b);
	g->look_at = bts_now_ms() + HOLDER_MS;
}

/* ---- an owner: what holders ask over our peer socket ---- */

static void owner_work(struct bts *b)
{
	struct bts_gattd *g = b->gatt;
	int i, fd;

	while (g->peer_lfd >= 0 && (fd = accept4(g->peer_lfd, NULL, NULL, SOCK_CLOEXEC | SOCK_NONBLOCK)) >= 0) {
		for (i = 0; i < G_HOLDERS && g->holders[i] >= 0; i++)
			;
		if (i == G_HOLDERS) {
			close(fd);
			continue;
		}
		g->holders[i] = fd;
		watch(b, fd);
	}
	for (i = 0; i < G_HOLDERS && b->gatt; i++) {
		union { struct g_msg m; uint8_t raw[2 + G_CONNS * sizeof(struct g_handed)]; } u;
		union { struct cmsghdr h; char buf[CMSG_SPACE(sizeof(int) * (1 + G_CONNS))]; } cm;
		struct iovec iov = { &u, sizeof(u) };
		ssize_t n = 1;

		while (b->gatt && g->holders[i] >= 0) {
			struct msghdr mh = { .msg_iov = &iov, .msg_iovlen = 1, .msg_control = cm.buf, .msg_controllen = sizeof(cm.buf) };
			struct cmsghdr *h;
			int fds[1 + G_CONNS], n_fds = 0;
			struct g_msg rsp;

			n = recvmsg(g->holders[i], &mh, MSG_DONTWAIT | MSG_CMSG_CLOEXEC);
			if (n <= 0)
				break;
			h = CMSG_FIRSTHDR(&mh);
			if (h && h->cmsg_level == SOL_SOCKET && h->cmsg_type == SCM_RIGHTS) {
				n_fds = (int)((h->cmsg_len - CMSG_LEN(0)) / sizeof(int));
				if (n_fds > 1 + G_CONNS)
					n_fds = 1 + G_CONNS;
				memcpy(fds, CMSG_DATA(h), sizeof(int) * (size_t)n_fds);
			}
			if (u.raw[0] == M_HANDOVER) {
				adopt(b, u.raw, (size_t)n, fds, n_fds);
				continue;
			}
			for (fd = 0; fd < n_fds; fd++)
				close(fds[fd]);
			if (n < (ssize_t)MSG_HEAD || u.m.len > sizeof(u.m.data) || n != (ssize_t)(MSG_HEAD + u.m.len))
				continue;
			if (u.m.type != M_READ && u.m.type != M_WRITE && u.m.type != M_SUBSCRIBE && u.m.type != M_ROOM)
				continue;
			serve(b, &u.m, &rsp);
			if (b->gatt && g->holders[i] >= 0 && rsp.type && !(u.m.type == M_WRITE && u.m.status))
				msg_send(g->holders[i], &rsp);
		}
		if (b->gatt && g->holders[i] >= 0 && (n == 0 || (n < 0 && errno != EAGAIN && errno != EINTR)))
			unwatch_close(b, &g->holders[i]);
	}
}

/* ---- from bts_dispatch() ---- */

int64_t bts_gatt_due(struct bts *b)
{
	struct bts_gattd *g = b->gatt;
	int64_t due = 0;
	int i;

	if (!g)
		return 0;
	if (g->claim < 0)
		return g->mine ? g->try_at : 0;
	due = g->look_at;
	for (i = 0; i < G_CONNS; i++)
		if (g->conns[i].fd >= 0 && g->conns[i].wait_id && g->conns[i].wait_until < due)
			due = g->conns[i].wait_until;
	return due;
}

void bts_gatt_work(struct bts *b)
{
	struct bts_gattd *g = b->gatt;
	int64_t now = bts_now_ms();

	if (!g)
		return;
	owner_work(b);
	if (!(g = b->gatt))
		return;
	if (g->claim >= 0 && !g->mine) {	/* nothing of ours left: a program that has a service should serve */
		resign(b, 1);
		return;
	}
	if (g->claim < 0 && g->mine && now >= g->try_at && b->index >= 0) {
		g->try_at = now + HOLDER_MS;
		g->claim = bts_claim(b->run, "gatt-holder", b->name);
		if (g->claim >= 0) {
			g->att_lfd = att_listen(b);
			if (g->att_lfd < 0) {
				bts_release(b->run, "gatt-holder", g->claim);
				g->claim = -1;
			} else {
				watch(b, g->att_lfd);
				load_table(b);
				g->look_at = now + HOLDER_MS;
			}
		}
	}
	if (g->claim >= 0)
		holder_work(b, now);
}

/* ---- services ---- */

static void put_uuid(uint8_t out[16], const unsigned char *uuid, unsigned len)
{
	unsigned i;

	for (i = 0; i < len; i++)	/* written with the first byte first, sent with the last byte first */
		out[i] = uuid[len - 1 - i];
}

static int peer_socket(struct bts *b)
{
	struct sockaddr_un a = { .sun_family = AF_UNIX };
	int fd;

	if (snprintf(a.sun_path, sizeof(a.sun_path), "%s/peer/%s", b->run, b->name) >= (int)sizeof(a.sun_path))
		return -1;
	unlink(a.sun_path);	/* ours, from an earlier life: the name is claimed */
	fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
	if (fd < 0)
		return -1;
	if (bind(fd, (struct sockaddr *)&a, sizeof(a)) < 0 || chmod(a.sun_path, 0660) < 0 || listen(fd, 4) < 0) {
		close(fd);
		return -1;
	}
	return fd;
}

struct bts_item *bts_gatt_add(struct bts *b, const struct bts_gatt *spec)
{
	struct bts_gattd *g = b->gatt;
	struct g_desc d = { 0 };
	struct bts_item *it;
	char dir[PATH_LEN], file[NAME_MAX_LEN + 16];
	unsigned k;
	int i;

	if ((spec->uuid_len != 2 && spec->uuid_len != 16) || !spec->uuid || spec->n_chrcs > G_CHRCS || (spec->n_chrcs && !spec->chrcs)) {
		bts_fail(EINVAL, "a GATT service: a UUID of 2 or 16 bytes and at most %d characteristics", G_CHRCS);
		return NULL;
	}
	d.ulen = (uint8_t)spec->uuid_len;
	put_uuid(d.uuid, spec->uuid, spec->uuid_len);
	d.n = (uint8_t)spec->n_chrcs;
	for (k = 0; k < spec->n_chrcs; k++) {
		const struct bts_chrc *c = &spec->chrcs[k];

		if ((c->uuid_len != 2 && c->uuid_len != 16) || !c->uuid) {
			bts_fail(EINVAL, "a characteristic's UUID: 2 or 16 bytes");
			return NULL;
		}
		d.c[k].ulen = (uint8_t)c->uuid_len;
		put_uuid(d.c[k].uuid, c->uuid, c->uuid_len);
		d.c[k].props = (uint8_t)(c->properties & (BTS_CHRC_READ | BTS_CHRC_WRITE | BTS_CHRC_WRITE_NO_ANSWER | BTS_CHRC_NOTIFY));
		d.c[k].enc = (uint8_t)!!c->encrypted;
	}
	if (!g) {
		g = b->gatt = calloc(1, sizeof(*g));
		if (!g)
			return NULL;
		g->claim = g->att_lfd = -1;
		for (i = 0; i < G_CONNS; i++)
			g->conns[i].fd = -1;
		for (i = 0; i < G_LINKS; i++)
			g->links[i].fd = -1;
		for (i = 0; i < G_HOLDERS; i++)
			g->holders[i] = -1;
		g->peer_lfd = peer_socket(b);
		if (g->peer_lfd < 0) {
			bts_fail(errno, "this program's socket in %s/peer: %s", b->run, strerror(errno));
			free(g);
			b->gatt = NULL;
			return NULL;
		}
		watch(b, g->peer_lfd);
	}
	it = calloc(1, sizeof(*it));
	if (!it)
		return NULL;
	it->b = b;
	it->kind = BTS_GATT_SERVICE;
	it->gatt_seq = g->seq++;
	it->g_read = spec->read;
	it->g_write = spec->write;
	it->g_subscribed = spec->subscribed;
	snprintf(dir, sizeof(dir), "%s/gatt", b->run);
	snprintf(file, sizeof(file), "%s.%u", b->name, it->gatt_seq);
	it->claim = bts_claim_data(dir, file, &d, 18 + (size_t)d.n * sizeof(struct g_chrc));
	if (it->claim < 0) {
		bts_fail(errno, "the service's description: %s", strerror(errno));
		free(it);
		return NULL;
	}
	it->state = BTS_ITEM_UP;
	it->told = BTS_ITEM_PENDING;
	it->next = b->items;
	b->items = it;
	b->generation++;
	g->mine++;
	g->try_at = g->look_at = bts_now_ms();
	return it;
}

void bts_gatt_remove(struct bts_item *it)
{
	struct bts *b = it->b;
	char dir[PATH_LEN], file[NAME_MAX_LEN + 16];

	snprintf(dir, sizeof(dir), "%s/gatt", b->run);
	snprintf(file, sizeof(file), "%s.%u", b->name, it->gatt_seq);
	bts_release(dir, file, it->claim);
	if (b->gatt) {
		b->gatt->mine--;
		b->gatt->look_at = bts_now_ms();
	}
}

/* At the leave, before the items go: the holder's place to another program, with the devices that are connected. */
void bts_gatt_drop(struct bts *b)
{
	struct bts_gattd *g = b->gatt;
	char path[PATH_LEN];
	int i;

	if (!g)
		return;
	resign(b, 1);
	for (i = 0; i < G_HOLDERS; i++)
		unwatch_close(b, &g->holders[i]);
	unwatch_close(b, &g->peer_lfd);
	snprintf(path, sizeof(path), "%s/peer/%s", b->run, b->name);
	unlink(path);
	/* the items are removed after this, and look at b->gatt: it stays until they are gone */
	free(g->attrs);
	g->attrs = NULL;
	g->n_attrs = g->n_svcs = 0;
}
