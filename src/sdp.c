// SPDX-License-Identifier: BSD-2-Clause
/*
 * SDP: the records of RFCOMM services, and the server that answers for them on PSM 1.
 *
 * A program writes each record it offers to a file in sdp/, which is a claim: it is locked for
 * as long as the program runs. The kernel lets one program listen on PSM 1. Every program that
 * has a record tries to; the one that succeeds serves the records of all of them, and the
 * others try again every two seconds, so that one of them takes over when the server goes.
 *
 * The server is btconsole's, which is bluetoothd's (BlueZ src/sdpd-*.c) cut down:
 *   0x00000000  the server itself: class 0x1000, version 1.0, database state
 *   0x00000001  the public browse group
 *   0x00010000  Device ID: PnP 1.03, 1d6b:0246 version 5.85, source USB
 *   then the records in sdp/.
 * A search matches a record that holds every UUID of the pattern anywhere in it; attributes go
 * out in id order, cut to what the request and the channel's MTU allow, with bluetoothd's 8-byte
 * continuation state (timestamp, bytes sent).
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <endian.h>
#include <errno.h>
#include <fcntl.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "internal.h"

#define SOL_L2CAP		6
#define L2CAP_OPTIONS		1
#define MAX_RECS		16
#define MAX_SDP_CLIENTS		8
#define SDP_IDLE_MS		30000	/* a client that asks nothing for this long is closed: SDP needs no pairing */
#define SDP_RETRY_MS		2000

struct l2cap_options { uint16_t omtu, imtu, flush_to; uint8_t mode, fcs, max_tx; uint16_t txwin_size; };

struct rec {
	uint32_t handle;
	uint16_t len;
	uint8_t data[600];	/* (attribute id, value) pairs in id order, without the outer sequence */
};

struct bts_sdp {
	int lfd;			/* the listener on PSM 1 while this program is the server, else -1 */
	struct { int fd; uint16_t mtu; int64_t idle; } clients[MAX_SDP_CLIENTS];
	struct rec recs[MAX_RECS];
	int n_recs;
	uint32_t db_state;
	int64_t retry;			/* when to try for the server's place again */
	int mine;			/* how many records this program has */
	unsigned seq;
};

/*
 * The server's state while a request is handled: one adapter's at a time, in each thread. A
 * program may have an adapter in one thread and another in the next.
 */
static _Thread_local struct bts_sdp *S;
#define recs		(S->recs)
#define n_recs		(S->n_recs)
#define db_state	(S->db_state)

/* Writing data elements */
static uint8_t *de_u16(uint8_t *p, unsigned v) { *p++ = 0x09; *p++ = v >> 8; *p++ = v; return p; }
static uint8_t *de_u32(uint8_t *p, uint32_t v) { *p++ = 0x0a; *p++ = v >> 24; *p++ = v >> 16; *p++ = v >> 8; *p++ = v; return p; }
static uint8_t *de_uuid16(uint8_t *p, unsigned v) { *p++ = 0x19; *p++ = v >> 8; *p++ = v; return p; }
static uint8_t *de_bool(uint8_t *p, int v) { *p++ = 0x28; *p++ = !!v; return p; }
static uint8_t *de_seq(uint8_t *p) { *p = 0x35; return p + 2; }		/* its length is set by de_end */
static uint8_t *de_end(uint8_t *seq, uint8_t *p) { seq[-1] = p - seq; return p; }
#define ATTR(p, id)	de_u16(p, id)

/* The length of the data element at p, header included, or 0 if it doesn't fit in n bytes. */
static size_t de_size(const uint8_t *p, size_t n)
{
	unsigned type, sz;
	size_t h = 1, len;

	if (!n)
		return 0;	/* before p[0]: there may be no byte there */
	type = p[0] >> 3;
	sz = p[0] & 7;
	if (type == 0)
		len = 0;
	else if (sz < 5)
		len = (type == 1 || type == 2 || type == 3 || type == 5) ? 1u << sz : 0;
	else if (sz == 5 && n >= 2)
		len = p[1], h = 2;
	else if (sz == 6 && n >= 3)
		len = p[1] << 8 | p[2], h = 3;
	else if (sz == 7 && n >= 5)
		len = (size_t)p[1] << 24 | p[2] << 16 | p[3] << 8 | p[4], h = 5;
	else
		return 0;
	if (type == 0 && sz)
		return 0;
	return h + len <= n ? h + len : 0;
}

static size_t de_hdr(const uint8_t *p)
{
	unsigned sz = p[0] & 7;

	return sz == 5 ? 2 : sz == 6 ? 3 : sz == 7 ? 5 : 1;
}

/* A UUID data element as 128 bits (the Bluetooth base for 16 and 32), into u; 0 if it isn't one. */
static int de_uuid(const uint8_t *p, size_t n, uint8_t u[16])
{
	static const uint8_t base[16] = { 0, 0, 0, 0, 0, 0, 0x10, 0, 0x80, 0, 0, 0x80, 0x5f, 0x9b, 0x34, 0xfb };

	memcpy(u, base, 16);
	if (p[0] == 0x19 && n >= 3)
		memcpy(u + 2, p + 1, 2);
	else if (p[0] == 0x1a && n >= 5)
		memcpy(u, p + 1, 4);
	else if (p[0] == 0x1c && n >= 17)
		memcpy(u, p + 1, 16);
	else
		return 0;
	return 1;
}

/* Does the element at p (of n bytes) hold UUID u anywhere? */
static int de_has_uuid(const uint8_t *p, size_t n, const uint8_t u[16])
{
	uint8_t v[16];
	size_t len, h;

	while (n && (len = de_size(p, n))) {
		if (de_uuid(p, len, v) && !memcmp(u, v, 16))
			return 1;
		if ((p[0] >> 3) == 6 || (p[0] >> 3) == 7) {	/* sequence, alternative */
			h = de_hdr(p);
			if (de_has_uuid(p + h, len - h, u))
				return 1;
		}
		p += len;
		n -= len;
	}
	return 0;
}

static void add_rec(uint32_t handle, const uint8_t *data, size_t len)
{
	struct rec *r;

	if (n_recs == MAX_RECS || len + 8 > sizeof(r->data))
		return;
	r = &recs[n_recs++];
	r->handle = handle;
	/* attribute 0, its handle, first: the record handle the server gave it */
	de_u32(ATTR(r->data, 0x0000), handle);
	memcpy(r->data + 8, data, len);
	r->len = (uint16_t)(8 + len);
}

static void own_records(void)
{
	uint8_t d[200], *p, *s;

	p = d;
	s = de_seq(ATTR(p, 0x0001));
	p = de_end(s, de_uuid16(s, 0x1000));
	s = de_seq(ATTR(p, 0x0200));
	p = de_end(s, de_u16(s, 0x0100));
	add_rec(0, d, (size_t)(p - d));	/* 0x0201, the database state, is added when it is asked for */

	p = d;
	s = de_seq(ATTR(p, 0x0001));
	p = de_end(s, de_uuid16(s, 0x1001));
	p = de_uuid16(ATTR(p, 0x0200), 0x1002);
	add_rec(1, d, (size_t)(p - d));

	p = d;
	s = de_seq(ATTR(p, 0x0001));
	p = de_end(s, de_uuid16(s, 0x1200));
	s = de_seq(ATTR(p, 0x0005));
	p = de_end(s, de_uuid16(s, 0x1002));
	s = de_seq(ATTR(p, 0x0009));
	{
		uint8_t *t = de_seq(s);

		p = de_end(s, de_end(t, de_u16(de_uuid16(t, 0x1200), 0x0103)));
	}
	p = de_u16(ATTR(p, 0x0200), 0x0103);
	p = de_u16(ATTR(p, 0x0201), 0x1d6b);
	p = de_u16(ATTR(p, 0x0202), 0x0246);
	p = de_u16(ATTR(p, 0x0203), 0x0555);
	p = de_bool(ATTR(p, 0x0204), 1);
	p = de_u16(ATTR(p, 0x0205), 0x0002);
	add_rec(0x10000, d, (size_t)(p - d));
}

static int select_attrs(const struct rec *r, const uint8_t *list, size_t ln, uint8_t *out, size_t max)
{
	uint8_t state[8];
	size_t n = 0, i, len, vlen;
	const uint8_t *p;

	for (p = r->data; p < r->data + r->len; p += 3 + vlen) {
		unsigned id = p[1] << 8 | p[2];
		int want = 0;

		vlen = de_size(p + 3, r->data + r->len - p - 3);
		for (i = 0; i < ln && (len = de_size(list + i, ln - i)); i += len) {
			if (list[i] == 0x09 && len == 3)
				want |= id == (unsigned)(list[i + 1] << 8 | list[i + 2]);
			else if (list[i] == 0x0a && len == 5)
				want |= id >= (unsigned)(list[i + 1] << 8 | list[i + 2]) && id <= (unsigned)(list[i + 3] << 8 | list[i + 4]);
			else
				return -1;
		}
		if (want && n + 3 + vlen <= max) {
			memcpy(out + n, p, 3 + vlen);
			n += 3 + vlen;
		}
		/* the server's database state goes right after its version list (0x0200) */
		if (want && r->handle == 0 && id == 0x0200 && n + 8 <= max) {
			for (i = 0; i < ln && (len = de_size(list + i, ln - i)); i += len)
				if ((list[i] == 0x09 && (list[i + 1] << 8 | list[i + 2]) == 0x0201) ||
				    (list[i] == 0x0a && (list[i + 1] << 8 | list[i + 2]) <= 0x0201 && (list[i + 3] << 8 | list[i + 4]) >= 0x0201))
					break;
			if (i < ln) {
				de_u32(ATTR(state, 0x0201), db_state);
				memcpy(out + n, state, 8);
				n += 8;
			}
		}
	}
	return n;
}

/* A search pattern, a sequence of UUIDs: does the record have them all? -1: not a pattern. */
static int matches(const struct rec *r, const uint8_t *pat, size_t n)
{
	uint8_t u[16];
	size_t i, len;

	for (i = 0; i < n && (len = de_size(pat + i, n - i)); i += len) {
		if (!de_uuid(pat + i, len, u))
			return -1;
		if (!de_has_uuid(r->data, r->len, u))
			return 0;
	}
	return 1;
}

static size_t sdp_error(uint8_t *rsp, unsigned code)
{
	rsp[0] = 0x01;
	rsp[5] = code >> 8;
	rsp[6] = code;
	return 2;
}

/*
 * A sequence around the m bytes at at + 3: with a one-byte length where it fits, as bluetoothd's
 * sdp_gen_pdu() writes them, else two. Its whole size.
 */
static size_t seq_wrap(uint8_t *at, size_t m)
{
	if (m < 256) {
		memmove(at + 2, at + 3, m);
		at[0] = 0x35;
		at[1] = m;
		return 2 + m;
	}
	at[0] = 0x36;
	at[1] = m >> 8;
	at[2] = m;
	return 3 + m;
}

/* bluetoothd's continuation state after o: 8 bytes, the timestamp and how far we got; its end. */
static uint8_t *cont_state(uint8_t *o, uint32_t ts, unsigned sent)
{
	memset(o, 0, 9);
	o[0] = 8;
	o[1] = ts; o[2] = ts >> 8; o[3] = ts >> 16; o[4] = ts >> 24;
	o[5] = sent & 0xff;
	o[6] = sent >> 8;
	return o + 9;
}

/* One request; the response's parameters into rsp + 5, their length returned. */
static size_t sdp_request(uint16_t mtu, const uint8_t *req, size_t n, uint8_t *rsp)
{
	uint8_t whole[4096];
	size_t plen = n >= 5 ? (size_t)(req[3] << 8 | req[4]) : 0, i, pl = 0, al = 0, len, total = 0, off = 0, max;
	const uint8_t *p = req + 5, *end = req + 5 + plen, *pat = NULL, *attrs = NULL;
	uint32_t handle = 0;
	unsigned maxv = 0;
	int k, m;

	if (n < 5 || 5 + plen != n)
		return sdp_error(rsp, 0x0004);	/* invalid PDU size */
	switch (req[0]) {
	case 0x02:	/* ServiceSearch: pattern, maximum count, continuation */
	case 0x06:	/* ServiceSearchAttribute: pattern, maximum bytes, attribute list, continuation */
		pat = p;
		if (!(pl = de_size(p, end - p)) || p[0] != 0x35 || end - p < (ptrdiff_t)pl + 2)
			return sdp_error(rsp, 0x0003);
		maxv = p[pl] << 8 | p[pl + 1];
		p += pl + 2;
		break;
	case 0x04:	/* ServiceAttribute: handle, maximum bytes, attribute list, continuation */
		if (plen < 7)
			return sdp_error(rsp, 0x0003);
		handle = (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3];
		maxv = p[4] << 8 | p[5];
		p += 6;
		break;
	default:
		return sdp_error(rsp, 0x0003);
	}
	if (req[0] != 0x02) {
		attrs = p;
		if (p >= end || !(al = de_size(p, end - p)) || p[0] != 0x35)
			return sdp_error(rsp, 0x0003);
		p += al;
		if (maxv < 7)
			return sdp_error(rsp, 0x0003);
	}
	/* the continuation state: what we sent, as bytes (attributes) or records (a search) */
	if (p >= end || p + 1 + p[0] != end || (p[0] && p[0] != 8))
		return sdp_error(rsp, p >= end ? 0x0003 : 0x0005);
	if (p[0])
		off = p[5] | p[6] << 8;

	if (req[0] == 0x02) {
		uint8_t *o = rsp + 9;
		unsigned found = 0, sent = 0, room = (mtu - 5 - 4 - 9) / 4;

		for (k = 0; k < n_recs; k++) {
			if ((m = matches(&recs[k], pat + 2, pl - 2)) < 0)
				return sdp_error(rsp, 0x0003);
			if (!m || found == maxv)
				continue;
			if (found++ >= off && sent < room) {
				o[0] = recs[k].handle >> 24; o[1] = recs[k].handle >> 16; o[2] = recs[k].handle >> 8; o[3] = recs[k].handle;
				o += 4;
				sent++;
			}
		}
		rsp[0] = 0x03;
		rsp[5] = found >> 8; rsp[6] = found;
		rsp[7] = sent >> 8; rsp[8] = sent;
		if (off + sent < found)
			o = cont_state(o, 0, off + sent);
		else
			*o++ = 0;
		return o - (rsp + 5);
	}
	/* all of the answer, then the part of it that goes in this response */
	if (req[0] == 0x04) {
		for (k = 0; k < n_recs && recs[k].handle != handle; k++)
			;
		if (k == n_recs)
			return sdp_error(rsp, 0x0002);	/* invalid record handle */
		if ((m = select_attrs(&recs[k], attrs + de_hdr(attrs), al - de_hdr(attrs), whole + 3, sizeof(whole) - 3)) < 0)
			return sdp_error(rsp, 0x0003);
		total = seq_wrap(whole, m);
	} else {
		total = 3;
		for (k = 0; k < n_recs; k++) {
			if ((m = matches(&recs[k], pat + 2, pl - 2)) < 0)
				return sdp_error(rsp, 0x0003);
			if (!m || total + 3 > sizeof(whole))
				continue;
			m = select_attrs(&recs[k], attrs + de_hdr(attrs), al - de_hdr(attrs), whole + total + 3,
					 sizeof(whole) - total - 3);
			if (m < 0)
				return sdp_error(rsp, 0x0003);
			if (!m)
				continue;	/* bluetoothd leaves out a record with none of the attributes */
			total += seq_wrap(whole + total, m);
		}
		total = seq_wrap(whole, total - 3);
	}
	if (off > total)
		return sdp_error(rsp, 0x0005);
	max = mtu - 5 - 4 - 9 - 2;	/* as service_attr_req(): header, handle, continuation, count */
	if (max > maxv)
		max = maxv;
	len = total - off > max ? max : total - off;
	rsp[0] = req[0] + 1;
	rsp[5] = len >> 8; rsp[6] = len;
	memcpy(rsp + 7, whole + off, len);
	i = 7 + len;
	if (off + len < total)
		return cont_state(rsp + i, db_state, off + len) - (rsp + 5);
	rsp[i++] = 0;
	return i - 5;
}


/* ---- the records in sdp/ ---- */

/* A record's handle, from its file's name: the same whichever program serves. */
static uint32_t handle_of(const char *name)
{
	uint32_t h = 2166136261u;
	int k, again;

	while (*name)
		h = (h ^ (uint8_t)*name++) * 16777619u;
	h = 0x10001 + (h & 0xffff);
	do {
		for (again = 0, k = 0; k < n_recs; k++)
			if (recs[k].handle == h) {
				h++;
				again = 1;
			}
	} while (again);
	return h;
}

/* The server's own records, and every program's: read again for each client, so always as the directory is. */
static void load_records(struct bts *b)
{
	char dir[PATH_LEN], path[PATH_LEN + 300];
	uint8_t data[600];
	struct dirent *e;
	uint32_t sum = 0;
	ssize_t n;
	DIR *d;
	int fd, i;

	n_recs = 0;
	own_records();
	snprintf(dir, sizeof(dir), "%s/sdp", b->run);
	d = opendir(dir);
	while (d && (e = readdir(d))) {
		if (e->d_name[0] == '.')
			continue;
		snprintf(path, sizeof(path), "%s/%s", dir, e->d_name);
		fd = bts_claim_dead(path);
		if (fd >= 0) {		/* its program has gone */
			bts_claim_bury(path, fd);
			continue;
		}
		fd = open(path, O_RDONLY | O_CLOEXEC);
		if (fd < 0)
			continue;
		n = read(fd, data, sizeof(data));
		close(fd);
		/* whole (attribute id, value) pairs, or it is not a record */
		for (i = 0; n > 0 && i < n; ) {
			size_t v = i + 3 <= n && data[i] == 0x09 ? de_size(data + i + 3, (size_t)(n - i - 3)) : 0;

			if (!v)
				break;
			i += 3 + (int)v;
		}
		if (n > 0 && i == n)
			add_rec(handle_of(e->d_name), data, (size_t)n);
	}
	if (d)
		closedir(d);
	for (i = 0; i < n_recs; i++)
		sum = sum * 31 + recs[i].handle + recs[i].len;
	db_state = sum;
}

/*
 * The record of an RFCOMM service, as a claim in sdp/: its class (a UUID of 2 or 16 bytes, as it
 * is written), RFCOMM on its channel, the public browse group, its name. The claim's file, or -1.
 */
int bts_sdp_publish(struct bts *b, const uint8_t *uuid, unsigned uuid_len, unsigned channel, const char *name, char *file, size_t file_len)
{
	uint8_t d[200], *p = d, *s, *t;
	size_t nl = name ? strlen(name) : 0;
	char dir[PATH_LEN];
	int fd;

	if ((uuid_len != 2 && uuid_len != 16) || nl > 60) {
		bts_fail(EINVAL, "a service: a UUID of 2 or 16 bytes, and a name of at most 60");
		return -1;
	}
	if (!b->sdp) {
		b->sdp = calloc(1, sizeof(*b->sdp));
		if (!b->sdp)
			return -1;
		b->sdp->lfd = -1;
		for (fd = 0; fd < MAX_SDP_CLIENTS; fd++)
			b->sdp->clients[fd].fd = -1;
	}
	s = de_seq(ATTR(p, 0x0001));	/* the service's classes */
	if (uuid_len == 2)
		t = de_uuid16(s, (unsigned)(uuid[0] << 8 | uuid[1]));
	else {
		*s = 0x1c;
		memcpy(s + 1, uuid, 16);
		t = s + 17;
	}
	p = de_end(s, t);
	s = de_seq(ATTR(p, 0x0004));	/* how to reach it: L2CAP, then RFCOMM on the channel */
	{
		uint8_t *q = de_seq(s);

		t = de_end(q, de_uuid16(q, 0x0100));
	}
	{
		uint8_t *q = de_seq(t), *u = de_uuid16(q, 0x0003);

		*u++ = 0x08;	/* an 8-bit number: the channel */
		*u++ = (uint8_t)channel;
		t = de_end(q, u);
	}
	p = de_end(s, t);
	s = de_seq(ATTR(p, 0x0005));	/* found by browsing */
	p = de_end(s, de_uuid16(s, 0x1002));
	if (nl) {
		p = ATTR(p, 0x0100);
		*p++ = 0x25;
		*p++ = (uint8_t)nl;
		memcpy(p, name, nl);
		p += nl;
	}
	snprintf(dir, sizeof(dir), "%s/sdp", b->run);
	snprintf(file, file_len, "%s.%u", b->name, b->sdp->seq++);
	fd = bts_claim_data(dir, file, d, (size_t)(p - d));
	if (fd < 0) {
		bts_fail(errno, "the service's record: %s", strerror(errno));
		return -1;
	}
	b->sdp->mine++;
	b->sdp->retry = bts_now_ms();	/* stand for the server's place */
	return fd;
}

void bts_sdp_unpublish(struct bts *b, const char *file, int fd)
{
	char dir[PATH_LEN];

	snprintf(dir, sizeof(dir), "%s/sdp", b->run);
	bts_release(dir, file, fd);
	if (b->sdp && b->sdp->mine)
		b->sdp->mine--;
}

/* ---- the server ---- */

/* A listener on PSM 1 of adapter ADDR: needs CAP_NET_BIND_SERVICE. -1 with EADDRINUSE: another program is the server. */
int bts_sdp_socket(const uint8_t addr[6])
{
	struct sockaddr_l2 a = { .l2_family = AF_BLUETOOTH, .l2_psm = htole16(1) };
	int fd = socket(AF_BLUETOOTH, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, BTPROTO_L2CAP), e;

	if (fd < 0)
		return -1;
	memcpy(a.l2_bdaddr, addr, 6);
	if (bind(fd, (struct sockaddr *)&a, sizeof(a)) < 0 || listen(fd, 4) < 0) {
		e = errno;
		close(fd);
		errno = e;
		return -1;
	}
	return fd;
}

static void client_close(struct bts *b, int c)
{
	epoll_ctl(b->ep, EPOLL_CTL_DEL, S->clients[c].fd, NULL);
	close(S->clients[c].fd);
	S->clients[c].fd = -1;
}

static void server_stop(struct bts *b)
{
	int c;

	for (c = 0; c < MAX_SDP_CLIENTS; c++)
		if (S->clients[c].fd >= 0)
			client_close(b, c);
	if (S->lfd >= 0) {
		epoll_ctl(b->ep, EPOLL_CTL_DEL, S->lfd, NULL);
		close(S->lfd);
		S->lfd = -1;
	}
}

int64_t bts_sdp_due(struct bts *b)
{
	int64_t due = 0;
	int c;

	if (!b->sdp)
		return 0;
	if (b->sdp->lfd < 0 && b->sdp->mine)
		due = b->sdp->retry;
	for (c = 0; c < MAX_SDP_CLIENTS; c++)
		if (b->sdp->clients[c].fd >= 0 && (!due || b->sdp->clients[c].idle < due))
			due = b->sdp->clients[c].idle;
	return due;
}

/* From bts_dispatch(): stand for the server's place, and as the server answer what is asked. */
void bts_sdp_work(struct bts *b)
{
	struct epoll_event ev = { .events = EPOLLIN };
	int64_t now = bts_now_ms();
	int c, s;

	if (!(S = b->sdp))
		return;
	if (S->lfd >= 0 && !S->mine)	/* nothing of ours left to serve: another program may have */
		server_stop(b);
	if (S->lfd < 0 && S->mine && now >= S->retry && b->index >= 0) {
		S->lfd = b->helped ? bts_helper("sdp", b->index, NULL) : bts_sdp_socket(b->addr);
		if (S->lfd >= 0 && epoll_ctl(b->ep, EPOLL_CTL_ADD, S->lfd, &ev) < 0) {
			close(S->lfd);
			S->lfd = -1;
		}
		S->retry = now + SDP_RETRY_MS;
	}
	if (S->lfd < 0)
		return;
	while ((s = accept4(S->lfd, NULL, NULL, SOCK_CLOEXEC | SOCK_NONBLOCK)) >= 0) {
		struct l2cap_options o = { .omtu = 672 };
		socklen_t ol = sizeof(o);

		for (c = 0; c < MAX_SDP_CLIENTS && S->clients[c].fd >= 0; c++)
			;
		if (c == MAX_SDP_CLIENTS || epoll_ctl(b->ep, EPOLL_CTL_ADD, s, &ev) < 0) {
			close(s);
			continue;
		}
		if (getsockopt(s, SOL_L2CAP, L2CAP_OPTIONS, &o, &ol) < 0 || o.omtu < 48)
			o.omtu = 672;
		if (o.omtu > 1024)
			o.omtu = 1024;
		S->clients[c].fd = s;
		S->clients[c].mtu = o.omtu;
		S->clients[c].idle = now + SDP_IDLE_MS;
		load_records(b);
	}
	for (c = 0; c < MAX_SDP_CLIENTS; c++) {
		uint8_t req[1024], rsp[1100];
		size_t len;
		ssize_t n;

		if (S->clients[c].fd < 0)
			continue;
		while ((n = read(S->clients[c].fd, req, sizeof(req))) > 0) {
			S->clients[c].idle = now + SDP_IDLE_MS;
			memset(rsp, 0, 16);
			len = sdp_request(S->clients[c].mtu, req, (size_t)n, rsp);
			rsp[1] = n >= 3 ? req[1] : 0;
			rsp[2] = n >= 3 ? req[2] : 0;
			rsp[3] = (uint8_t)(len >> 8);
			rsp[4] = (uint8_t)len;
			if (write(S->clients[c].fd, rsp, 5 + len) < 0) {
				n = 0;
				break;
			}
		}
		if (n == 0 || (n < 0 && errno != EAGAIN) || now >= S->clients[c].idle)
			client_close(b, c);
	}
}

void bts_sdp_drop(struct bts *b)
{
	if (!(S = b->sdp))
		return;
	server_stop(b);
	free(b->sdp);
	b->sdp = NULL;
}
