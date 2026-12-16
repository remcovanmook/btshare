// SPDX-License-Identifier: BSD-2-Clause
/*
 * Items, and the first kind: advertisements.
 *
 * An adapter has a few advertising slots (the kernel calls them instances). The kernel does not
 * know whose a slot is: a program that adds to a slot in use replaces what was there. So a slot
 * is claimed first, with a claim file adv/<slot>.
 *
 * Which slots are free is not something the kernel can be asked. Its list of slots in use leaves
 * out every slot whose number is above the count of slots in use (seen on 6.1: a lone
 * advertisement in slot 2 is on air and not in the list). So the claims decide, and slots are
 * taken from the highest number down: programs that do not use this library (bluetoothd,
 * btconsole serve) start at slot 1.
 *
 * Once added, an advertisement does not stay up by itself:
 *  - A device that connects ends a connectable advertisement, and the kernel does not start it
 *    again after the disconnect (6.1: it enables set 0, not the slot's). The slot still exists.
 *  - The kernel says yes to an advertisement before the adapter has had the commands, and does
 *    not say when the adapter refuses them.
 * So the library reads what goes between the kernel and the adapter about advertising, on a raw
 * HCI socket: it sees its slot's set being enabled, refused, or ended, and adds the advertisement
 * again when needed. (btconsole serve does the same for its one advertisement.)
 */
#define _GNU_SOURCE
#include <errno.h>
#include <linux/filter.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <sys/timerfd.h>
#include <unistd.h>

#include "internal.h"

#define ANSWER_MS	2000	/* an adapter that has not answered by then is off, or has no say */
#define RETRY_MS	1000
#define QUICK_TRIES	3
#define SLOW_MS		30000	/* after QUICK_TRIES refusals */

#define ADV_CONNECTABLE	(1u << 0)
#define ADV_DISCOVERABLE (1u << 1)
#define ADV_INTERVALS	(1u << 14)	/* Add Extended Advertising Parameters: the interval is given */

/* ---- which slot ---- */

/*
 * A slot for a new advertisement: from MAX down, not one the kernel lists as in use, the first
 * that CLAIM takes (it returns 0 or more). The slot, or 0 when there is none.
 */
int bts_advert_pick(unsigned max, const uint8_t *in_use, unsigned n_in_use, int (*claim)(void *ctx, unsigned slot), void *ctx)
{
	unsigned slot, i;

	for (slot = max; slot >= 1; slot--) {
		for (i = 0; i < n_in_use && in_use[i] != slot; i++)
			;
		if (i == n_in_use && claim(ctx, slot) >= 0)
			return (int)slot;
	}
	return 0;
}

struct claiming {
	struct bts *b;
	int fd;
};

static int claim_slot(void *ctx, unsigned slot)
{
	struct claiming *c = ctx;
	char dir[PATH_LEN], name[8];

	snprintf(dir, sizeof(dir), "%s/adv", c->b->run);
	snprintf(name, sizeof(name), "%u", slot);
	c->fd = bts_claim(dir, name, c->b->name);
	return c->fd;
}

/* ---- timer and notices ---- */

static void set_state(struct bts_item *it, enum bts_item_state s)
{
	it->state = s;
}

/* ---- the adapter's answers ---- */

void bts_watch_close(struct bts *b)
{
	if (b->watch < 0)
		return;
	epoll_ctl(b->ep, EPOLL_CTL_DEL, b->watch, NULL);
	close(b->watch);
	b->watch = -1;
}

/*
 * What the socket below lets through, as a program the kernel runs on every packet. The socket's
 * own filter (HCI_FILTER) chooses kinds of packet and of event, but takes every command, and
 * among the commands are the ones that give the adapter a device's keys. So: the advertising
 * commands (0x2006..0x200a, 0x2036..0x2039), the Command Complete and Command Status for them,
 * and LE Advertising Set Terminated. Nothing else, and it is locked: the helper passes the socket
 * to a program that may not see keys, and that program cannot take the filter off.
 *
 * A packet starts with its kind. X is where the opcode is; a load beyond the packet drops it.
 */
#define ST(code, k)		{ (code), 0, 0, (k) }
#define JMP(code, k, jt, jf)	{ BPF_JMP | (code) | BPF_K, (jt), (jf), (k) }
static struct sock_filter watch_filter[] = {
	/*  0 */ ST(BPF_LD | BPF_B | BPF_ABS, 0),
	/*  1 */ JMP(BPF_JEQ, 0x01, 7, 0),	/* a command: its opcode is at 1 */
	/*  2 */ JMP(BPF_JEQ, 0x04, 0, 19),	/* else an event */
	/*  3 */ ST(BPF_LD | BPF_B | BPF_ABS, 1),
	/*  4 */ JMP(BPF_JEQ, 0x0e, 6, 0),	/* Command Complete: opcode at 4 */
	/*  5 */ JMP(BPF_JEQ, 0x0f, 7, 0),	/* Command Status: opcode at 5 */
	/*  6 */ JMP(BPF_JEQ, 0x3e, 0, 15),	/* an LE event */
	/*  7 */ ST(BPF_LD | BPF_B | BPF_ABS, 3),
	/*  8 */ JMP(BPF_JEQ, 0x12, 12, 13),	/* LE Advertising Set Terminated */
	/*  9 */ ST(BPF_LDX | BPF_IMM, 1),
	/* 10 */ ST(BPF_JMP | BPF_JA, 3),
	/* 11 */ ST(BPF_LDX | BPF_IMM, 4),
	/* 12 */ ST(BPF_JMP | BPF_JA, 1),
	/* 13 */ ST(BPF_LDX | BPF_IMM, 5),
	/* 14 */ ST(BPF_LD | BPF_B | BPF_IND, 1),	/* the opcode's high byte: the LE commands */
	/* 15 */ JMP(BPF_JEQ, 0x20, 0, 6),
	/* 16 */ ST(BPF_LD | BPF_B | BPF_IND, 0),
	/* 17 */ JMP(BPF_JGE, 0x06, 0, 4),
	/* 18 */ JMP(BPF_JGT, 0x0a, 0, 2),
	/* 19 */ JMP(BPF_JGE, 0x36, 0, 2),
	/* 20 */ JMP(BPF_JGT, 0x39, 1, 0),
	/* 21 */ ST(BPF_RET | BPF_K, 0xffff),	/* pass */
	/* 22 */ ST(BPF_RET | BPF_K, 0),		/* drop */
};

/*
 * A raw HCI socket on adapter INDEX that gets the advertising commands to it, their Command
 * Complete and Command Status, and LE Advertising Set Terminated. Needs CAP_NET_RAW when the
 * filter is set; the socket keeps it.
 */
int bts_watch_socket(int index)
{
	struct sockaddr_hci a = { .hci_family = AF_BLUETOOTH, .hci_dev = (unsigned short)index, .hci_channel = HCI_CHANNEL_RAW };
	struct hci_filter f = { .type_mask = 1 << 1 | 1 << 4, .event_mask = { 1u << 0x0e | 1u << 0x0f, 1u << (0x3e - 32) } };
	struct sock_fprog prog = { .len = sizeof(watch_filter) / sizeof(watch_filter[0]), .filter = watch_filter };
	int fd = socket(AF_BLUETOOTH, SOCK_RAW | SOCK_CLOEXEC | SOCK_NONBLOCK, BTPROTO_HCI), one = 1;

	if (fd < 0)
		return -1;
	/* the filter before the bind: no packet arrives unfiltered */
	if (setsockopt(fd, SOL_SOCKET, SO_ATTACH_FILTER, &prog, sizeof(prog)) < 0 ||
	    setsockopt(fd, SOL_SOCKET, SO_LOCK_FILTER, &one, sizeof(one)) < 0 ||
	    bind(fd, (struct sockaddr *)&a, sizeof(a)) < 0 || setsockopt(fd, SOL_HCI, HCI_FILTER, &f, sizeof(f)) < 0) {
		close(fd);
		return -1;
	}
	return fd;
}

/* Without the socket, advertising goes unchecked. */
static void watch_open(struct bts *b)
{
	struct epoll_event ev = { .events = EPOLLIN };

	bts_watch_close(b);
	if (b->index < 0)
		return;
	b->watch = b->helped ? bts_helper("watch", b->index, NULL) : bts_watch_socket(b->index);
	if (b->watch < 0)
		return;
	if (epoll_ctl(b->ep, EPOLL_CTL_ADD, b->watch, &ev) < 0) {
		close(b->watch);
		b->watch = -1;
	}
	b->adv_cmd = 0;
}

static struct bts_item *by_slot(struct bts *b, int slot)
{
	struct bts_item *it;

	for (it = b->items; it; it = it->next)
		if (it->kind == BTS_ADVERT && it->slot == slot)
			return it;
	return NULL;
}

static void refused(struct bts_item *it)
{
	it->asked = 0;
	it->tries++;
	it->again = 1;
	it->due = bts_now_ms() + (it->tries < QUICK_TRIES ? RETRY_MS : SLOW_MS);
	if (it->tries >= QUICK_TRIES)
		set_state(it, BTS_ITEM_DOWN);
}

static void up(struct bts_item *it)
{
	it->asked = 0;
	it->tries = 0;
	it->due = 0;
	set_state(it, BTS_ITEM_UP);
}

/*
 * An answer to the advertising command last seen. adv_slot -1: a command of the older set, which
 * names no slot, so it may be any of ours; -2: a command for no slot in particular.
 */
static void answer(struct bts *b, unsigned op, unsigned status)
{
	struct bts_item *it;

	if (op != (unsigned)b->adv_cmd)
		return;
	b->adv_cmd = 0;
	if (b->adv_slot == -2)
		return;
	for (it = b->items; it; it = it->next) {
		if (it->kind != BTS_ADVERT || !it->asked || (b->adv_slot >= 0 && it->slot != b->adv_slot))
			continue;
		if (status)
			refused(it);
		else if ((op == 0x2039 || op == 0x200a) && b->adv_enable)
			up(it);
	}
}

static void watch_read(struct bts *b)
{
	uint8_t p[300];
	ssize_t n;

	while (b->watch >= 0 && (n = read(b->watch, p, sizeof(p))) > 0) {
		if (p[0] == 0x01 && n >= 4) {		/* a command: opcode (2), length, parameters */
			unsigned op = p[1] | p[2] << 8;

			if (op >= 0x2036 && op <= 0x2039) {	/* extended advertising: parameters, data, scan response, enable */
				b->adv_cmd = (int)op;
				b->adv_enable = op == 0x2039 && n >= 5 && p[4];
				/* enable: on/off, the number of sets, then the first set's handle */
				b->adv_slot = op == 0x2039 ? (n >= 7 && p[5] ? p[6] : -2) : n >= 5 ? p[4] : -2;
			} else if (op >= 0x2006 && op <= 0x200a) {	/* the older commands: one advertisement at a time */
				b->adv_cmd = (int)op;
				b->adv_enable = op == 0x200a && n >= 5 && p[4];
				b->adv_slot = -1;
			}
		} else if (p[0] == 0x04 && n >= 7 && p[1] == 0x0e) {	/* Command Complete: count, opcode, status */
			answer(b, p[4] | p[5] << 8, p[6]);
		} else if (p[0] == 0x04 && n >= 7 && p[1] == 0x0f) {	/* Command Status: status, count, opcode */
			answer(b, p[5] | p[6] << 8, p[3]);
		} else if (p[0] == 0x04 && n >= 6 && p[1] == 0x3e && p[3] == 0x12) {
			/* LE Advertising Set Terminated: status, the set. 0: a device has connected through it */
			struct bts_item *it = by_slot(b, p[5]);

			if (it && p[4] == 0 && !it->asked) {
				it->again = 1;
				it->due = bts_now_ms();
			}
		}
	}
}

/* ---- adding ---- */

/* Send the advertisement to the kernel. Its answer is only that the slot is noted. */
static void advert_send(struct bts_item *it)
{
	struct bts *b = it->b;
	uint8_t buf[11 + 62];
	int st = -1, plain = 1;

	it->again = 0;
	if (b->index < 0 || !(b->settings & SET_POWERED)) {	/* added again when the adapter is there and on */
		it->asked = 0;
		it->due = 0;
		set_state(it, BTS_ITEM_DOWN);
		return;
	}
	if (b->watch < 0)
		watch_open(b);
	it->asked = 1;
	it->due = bts_now_ms() + ANSWER_MS;
	if (it->state == BTS_ITEM_UP)
		set_state(it, BTS_ITEM_PENDING);

	if (it->min_ms) {	/* with an interval: parameters, then data; kernels before 5.11 have neither */
		uint32_t flags = it->flags | ADV_INTERVALS, lo = it->min_ms * 8 / 5, hi = it->max_ms * 8 / 5;	/* in 0.625 ms */
		uint8_t p[18] = { (uint8_t)it->slot, (uint8_t)flags, (uint8_t)(flags >> 8), (uint8_t)(flags >> 16), (uint8_t)(flags >> 24),
				  0, 0, 0, 0, (uint8_t)lo, (uint8_t)(lo >> 8), (uint8_t)(lo >> 16), (uint8_t)(lo >> 24),
				  (uint8_t)hi, (uint8_t)(hi >> 8), (uint8_t)(hi >> 16), (uint8_t)(hi >> 24), 127 };	/* tx power: no preference */

		st = bts_mgmt_cmd(b, (unsigned)b->index, OP_ADD_EXT_ADV_PARAMS, p, sizeof(p), NULL, 0, NULL);
		plain = st == 0x01;	/* unknown command */
		if (st == 0) {
			buf[0] = (uint8_t)it->slot;
			buf[1] = (uint8_t)it->data_len;
			buf[2] = (uint8_t)it->scan_rsp_len;
			memcpy(buf + 3, it->data, it->data_len);
			memcpy(buf + 3 + it->data_len, it->scan_rsp, it->scan_rsp_len);
			st = bts_mgmt_cmd(b, (unsigned)b->index, OP_ADD_EXT_ADV_DATA, buf, 3 + it->data_len + it->scan_rsp_len, NULL, 0, NULL);
		}
	}
	if (plain) {
		/* instance, flags (4), duration (2), timeout (2), the two lengths, the data */
		memset(buf, 0, 11);
		buf[0] = (uint8_t)it->slot;
		buf[1] = (uint8_t)it->flags;
		buf[9] = (uint8_t)it->data_len;
		buf[10] = (uint8_t)it->scan_rsp_len;
		memcpy(buf + 11, it->data, it->data_len);
		memcpy(buf + 11 + it->data_len, it->scan_rsp, it->scan_rsp_len);
		st = bts_mgmt_cmd(b, (unsigned)b->index, OP_ADD_ADVERTISING, buf, 11 + it->data_len + it->scan_rsp_len, NULL, 0, NULL);
	}
	if (st != 0)
		refused(it);
	else if (b->watch < 0)	/* nothing to check it with */
		up(it);
}

/* What the items want done: from bts_dispatch(), after the sockets have been read. */
void bts_advert_work(struct bts *b)
{
	struct bts_item *it;
	uint64_t ticks;
	int64_t now;

	if (read(b->timer, &ticks, sizeof(ticks)) < 0) { /* not due: fine */ }
	watch_read(b);
	now = bts_now_ms();
	for (it = b->items; it; it = it->next) {
		if (it->kind != BTS_ADVERT)
			continue;
		if (it->asked && it->due && now >= it->due) {
			/*
			 * No answer. An adapter that is off gets no commands. On one with the older
			 * commands several advertisements take turns, and this one's will come.
			 */
			if (b->index >= 0 && (b->settings & SET_POWERED))
				up(it);
			else {
				it->asked = 0;
				it->due = 0;
				set_state(it, BTS_ITEM_DOWN);
			}
		}
		if (it->again && (!it->due || now >= it->due))
			advert_send(it);
	}
	bts_arm(b);
}

/* Add every advertisement again: the adapter is back or on, or somebody has removed them. */
void bts_advert_again(struct bts *b)
{
	struct bts_item *it;

	for (it = b->items; it; it = it->next)
		if (it->kind == BTS_ADVERT) {
			it->again = 1;
			it->asked = 0;
			it->due = bts_now_ms();
		}
	bts_arm(b);
}

/* Events from the management socket. Nothing is sent from here (join.c: bts_mgmt_event()). */
void bts_advert_event(struct bts *b, unsigned ev, const uint8_t *p, size_t n)
{
	struct bts_item *it;

	switch (ev) {
	case EV_ADVERTISING_REMOVED:	/* by another program: ours are to stay */
		it = n >= 1 ? by_slot(b, p[0]) : NULL;
		if (it && !it->asked) {
			it->again = 1;
			it->due = bts_now_ms();
		}
		break;
	case EV_DEVICE_DISCONNECTED:	/* an adapter with the older commands advertises again only when asked */
		for (it = b->items; it; it = it->next)
			if (it->kind == BTS_ADVERT && (it->flags & ADV_CONNECTABLE) && !it->asked) {
				it->again = 1;
				it->due = bts_now_ms();
			}
		break;
	}
}

struct bts_item *bts_advert_add(struct bts *b, const struct bts_advert *a)
{
	uint8_t feat[8 + 32];
	struct claiming c = { .b = b, .fd = -1 };
	struct bts_item *it;
	size_t n;
	int slot;

	if (b->index < 0) {
		bts_fail(ENODEV, "the adapter has gone");
		return NULL;
	}
	if (a->data_len > (a->discoverable ? 28u : 31u) || a->scan_rsp_len > 31 || (a->data_len && !a->data) ||
	    (a->scan_rsp_len && !a->scan_rsp)) {
		bts_fail(EMSGSIZE, "an advertisement holds 31 bytes, 28 when discoverable, and 31 in its scan response");
		return NULL;
	}
	if ((a->min_ms || a->max_ms) && (a->min_ms < 20 || a->max_ms < a->min_ms || a->max_ms > 10240)) {
		bts_fail(EINVAL, "an advertising interval: 20 to 10240 ms, the first not above the second");
		return NULL;
	}
	/* supported flags (4), the two maximum lengths, the number of slots, how many are in use, those */
	if (bts_mgmt_cmd(b, (unsigned)b->index, OP_READ_ADV_FEATURES, NULL, 0, feat, sizeof(feat), &n) != 0 || n < 8) {
		bts_fail(EIO, "the adapter does not say how many advertisements it holds");
		return NULL;
	}
	it = calloc(1, sizeof(*it));
	if (!it)
		return NULL;
	slot = bts_advert_pick(feat[6], feat + 8, n - 8 < feat[7] ? (unsigned)(n - 8) : feat[7], claim_slot, &c);
	if (!slot) {
		free(it);
		bts_fail(ENOSPC, "every advertising slot of adapter %s is taken (it has %u)", b->addr_s, feat[6]);
		return NULL;
	}
	it->b = b;
	it->kind = BTS_ADVERT;
	it->slot = slot;
	it->claim = c.fd;
	it->flags = (a->connectable ? ADV_CONNECTABLE : 0) | (a->discoverable ? ADV_DISCOVERABLE : 0);
	it->min_ms = a->min_ms;
	it->max_ms = a->max_ms;
	it->data_len = a->data_len;
	it->scan_rsp_len = a->scan_rsp_len;
	if (a->data_len)
		memcpy(it->data, a->data, a->data_len);
	if (a->scan_rsp_len)
		memcpy(it->scan_rsp, a->scan_rsp, a->scan_rsp_len);
	it->state = it->told = BTS_ITEM_PENDING;
	it->next = b->items;
	b->items = it;
	b->generation++;
	advert_send(it);
	bts_arm(b);
	return it;
}

void bts_advert_remove(struct bts_item *it)
{
	struct bts *b = it->b;
	uint8_t slot = (uint8_t)it->slot;
	char dir[PATH_LEN], name[8];

	if (b->index >= 0)
		bts_mgmt_cmd(b, (unsigned)b->index, OP_REMOVE_ADVERTISING, &slot, 1, NULL, 0, NULL);
	snprintf(dir, sizeof(dir), "%s/adv", b->run);
	snprintf(name, sizeof(name), "%d", it->slot);
	bts_release(dir, name, it->claim);
}
