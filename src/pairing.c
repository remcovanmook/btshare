// SPDX-License-Identifier: BSD-2-Clause
/*
 * Pairing.
 *
 * The kernel does the pairing. What a program has to do is small, and only one program may do
 * it at a time, because the kernel asks every program and takes the answer of any:
 *
 *  - switch "bondable" on for as long as it takes, and put it back as it was;
 *  - say yes when the kernel asks whether a device may pair ("just works": nobody compares
 *    numbers), for the devices this program has to do with and for no other;
 *  - store the keys that the kernel announces, in the key directory.
 *
 * So there is a claim, "pairing". A program holds it while it has a pairing window (other devices
 * may pair with this machine) and while it pairs with a device before connecting to it. Programs
 * without the claim hear the same questions and keys, and leave them alone.
 *
 * A program that is not root cannot write the key directory: the helper stores the keys for it.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "internal.h"

#define PAIR_TRY_MS	5000	/* a pairing takes a second or two: one that has not ended has lost its first packet */
#define PAIR_TRIES	3
#define ST_ALREADY_PAIRED	0x13

struct bts_pair {
	int claim, users, bondable_was;
	int disc_set;			/* "discoverable" was switched on for the window */
	uint8_t asked[6];		/* the device whose pairing the window's program was asked about, */
	int asked_on, asked_yes;	/* while its link is up, and what it said */
	uint8_t confirm[4][7];		/* devices that the kernel asks about */
	int n_confirm;
	struct bts_newkeys keys;	/* of the pairing under way */
	int dirty;
	uint8_t failed[4][7];
	int n_failed;
	/* a pairing that this program started */
	int out_on, out_status, out_tries;	/* out_status -1: no answer yet */
	uint8_t out_peer[7];
	int64_t out_due;
	void (*out_done)(struct bts *b, void *ctx, int status);
	void *out_ctx;
};

/* A command whose answer is not waited for: it comes as an event (a pairing takes seconds). */
static void send_cmd(struct bts *b, unsigned op, const void *data, size_t len)
{
	uint8_t hdr[6] = { (uint8_t)op, (uint8_t)(op >> 8), (uint8_t)b->index, (uint8_t)(b->index >> 8), (uint8_t)len, (uint8_t)(len >> 8) };
	struct iovec iov[2] = { { hdr, 6 }, { (void *)data, len } };
	struct msghdr m = { .msg_iov = iov, .msg_iovlen = 2 };

	if (sendmsg(b->mgmt, &m, 0) < 0) { /* the answer's absence is noticed */ }
}

static int pair_begin(struct bts *b)
{
	struct bts_pair *pr = b->pair;
	uint8_t on = 1, io = 3;		/* NoInputNoOutput */

	if (!pr) {
		pr = b->pair = calloc(1, sizeof(*pr));
		if (!pr)
			return -1;
		pr->claim = -1;
	}
	if (pr->users++)
		return 0;
	pr->claim = bts_claim(b->run, "pairing", b->name);
	if (pr->claim < 0) {
		pr->users = 0;
		bts_fail(errno == EEXIST ? EBUSY : errno, errno == EEXIST ? "another program is pairing, or has a pairing window open" :
			 "the pairing claim: %s", strerror(errno));
		return -1;
	}
	pr->bondable_was = !!(b->settings & SET_BONDABLE);
	if (!pr->bondable_was)
		bts_mgmt_cmd(b, (unsigned)b->index, OP_SET_BONDABLE, &on, 1, NULL, 0, NULL);
	bts_mgmt_cmd(b, (unsigned)b->index, OP_SET_IO_CAPABILITY, &io, 1, NULL, 0, NULL);
	memset(&pr->keys, 0, sizeof(pr->keys));
	pr->dirty = pr->n_confirm = pr->n_failed = 0;
	return 0;
}

static void pair_end(struct bts *b)
{
	struct bts_pair *pr = b->pair;
	uint8_t off = 0;

	if (!pr || !pr->users || --pr->users)
		return;
	if (!pr->bondable_was && b->index >= 0)		/* as it was */
		bts_mgmt_cmd(b, (unsigned)b->index, OP_SET_BONDABLE, &off, 1, NULL, 0, NULL);
	bts_release(b->run, "pairing", pr->claim);
	pr->claim = -1;
}

/* The adapter can be found by classic devices while the window that asked for it is open. */
static void discoverable(struct bts *b, int on)
{
	struct bts_pair *pr = b->pair;
	uint8_t cp[3] = { (uint8_t)on, 0, 0 };	/* general, with no end of its own */

	if (b->index < 0 || !(b->settings & SET_BREDR))
		return;
	if (on) {
		if (b->settings & SET_DISCOVERABLE)
			return;		/* it was already: not ours to take away later */
		if (!(b->settings & SET_CONNECTABLE))	/* the kernel wants that first */
			b->set_connectable = bts_set_on(b, OP_SET_CONNECTABLE, "connectable") == 0 || b->set_connectable;
		if (bts_mgmt_cmd(b, (unsigned)b->index, OP_SET_DISCOVERABLE, cp, sizeof(cp), NULL, 0, NULL) == 0)
			pr->disc_set = 1;
	} else if (pr->disc_set) {
		pr->disc_set = 0;
		bts_mgmt_cmd(b, (unsigned)b->index, OP_SET_DISCOVERABLE, cp, sizeof(cp), NULL, 0, NULL);
	}
}

static struct bts_item *window(struct bts *b)
{
	struct bts_item *it;

	for (it = b->items; it; it = it->next)
		if (it->kind == BTS_PAIRING && it->until)
			return it;
	return NULL;
}

/* The adapter is back, and new: what a pairing under way had switched on, again. */
void bts_pair_again(struct bts *b)
{
	struct bts_pair *pr = b->pair;
	struct bts_item *it = window(b);
	uint8_t on = 1, io = 3;

	if (!pr || !pr->users || b->index < 0)
		return;
	if (!(b->settings & SET_BONDABLE))
		bts_mgmt_cmd(b, (unsigned)b->index, OP_SET_BONDABLE, &on, 1, NULL, 0, NULL);
	bts_mgmt_cmd(b, (unsigned)b->index, OP_SET_IO_CAPABILITY, &io, 1, NULL, 0, NULL);
	if (it && it->discoverable) {
		pr->disc_set = 0;
		discoverable(b, 1);
	}
}

/* ---- from the kernel: noted here, acted on in bts_pair_work() ---- */

static void keys_for(struct bts_pair *pr, const uint8_t addr[7])
{
	if (memcmp(pr->keys.peer, addr, 6) && (pr->keys.has_lk || pr->keys.n_ltk || pr->keys.has_irk))
		memset(&pr->keys, 0, sizeof(pr->keys));		/* another device: a pairing of its own */
	if (!pr->keys.has_lk && !pr->keys.n_ltk && !pr->keys.has_irk)
		memcpy(pr->keys.peer, addr, 7);
	pr->dirty = 1;
}

void bts_pair_event(struct bts *b, unsigned ev, const uint8_t *p, size_t n)
{
	struct bts_pair *pr = b->pair;

	if (!pr || !pr->users)	/* not ours to answer, and not ours to store */
		return;
	switch (ev) {
	case EV_CMD_COMPLETE:	/* opcode (2), status, what it returned */
	case EV_CMD_STATUS:
		if (n >= 3 && (p[0] | p[1] << 8) == OP_PAIR_DEVICE && pr->out_on)
			pr->out_status = p[2];
		break;
	case EV_USER_CONFIRM_REQUEST:	/* address (7), whether a person is to confirm, the number */
		if (n >= 7 && pr->n_confirm < 4)
			memcpy(pr->confirm[pr->n_confirm++], p, 7);
		break;
	case EV_NEW_LINK_KEY:	/* whether to store it, then the key */
		if (n >= 1 + sizeof(struct link_key) && p[0]) {
			keys_for(pr, p + 1);
			memcpy(&pr->keys.lk, p + 1, sizeof(struct link_key));
			pr->keys.has_lk = 1;
		}
		break;
	case EV_NEW_LTK:	/* whether to store it, then the key: one for each role at most */
		if (n >= 1 + sizeof(struct ltk) && p[0]) {
			keys_for(pr, p + 1);
			if (pr->keys.n_ltk < 2)
				memcpy(&pr->keys.ltk[pr->keys.n_ltk++], p + 1, sizeof(struct ltk));
		}
		break;
	case EV_NEW_IRK:	/* whether to store it, the private address it used (6), then identity address and key */
		if (n >= 7 + sizeof(struct irk) && p[0]) {
			keys_for(pr, p + 7);
			memcpy(&pr->keys.irk, p + 7, sizeof(struct irk));
			pr->keys.has_irk = 1;
		}
		break;
	case EV_DEVICE_DISCONNECTED:	/* its pairing is over: a key that comes later is another pairing's */
		if (n >= 6 && pr->asked_on && !memcmp(p, pr->asked, 6))
			pr->asked_on = 0;
		break;
	case EV_AUTH_FAILED:	/* address (7), why */
		if (n >= 7 && pr->n_failed < 4)
			memcpy(pr->failed[pr->n_failed++], p, 7);
		break;
	}
}

/* ---- a pairing that this program starts ---- */

static void out_send(struct bts *b)
{
	struct bts_pair *pr = b->pair;
	uint8_t cp[8];

	memcpy(cp, pr->out_peer, 7);
	cp[7] = 3;	/* NoInputNoOutput: "just works" */
	pr->out_status = -1;
	pr->out_due = bts_now_ms() + PAIR_TRY_MS;
	send_cmd(b, OP_PAIR_DEVICE, cp, sizeof(cp));
}

/*
 * Pair with PEER (TYPE: BDADDR_*). DONE hears how it went, from bts_dispatch(): 0 when the
 * devices are paired, also when they were already; else the kernel's status, or -1.
 */
int bts_pair_start(struct bts *b, const uint8_t peer[6], int type, void (*done)(struct bts *b, void *ctx, int status), void *ctx)
{
	struct bts_pair *pr;

	if (b->pair && b->pair->out_on) {
		bts_fail(EBUSY, "this program is pairing with another device");
		return -1;
	}
	if (pair_begin(b) < 0)
		return -1;
	pr = b->pair;
	pr->out_on = 1;
	pr->out_tries = 1;
	memcpy(pr->out_peer, peer, 6);
	pr->out_peer[6] = (uint8_t)type;
	pr->out_done = done;
	pr->out_ctx = ctx;
	out_send(b);
	return 0;
}

static void out_cancel(struct bts *b)
{
	struct bts_pair *pr = b->pair;

	if (pr->out_status < 0)
		bts_mgmt_cmd(b, (unsigned)b->index, OP_CANCEL_PAIR_DEVICE, pr->out_peer, 7, NULL, 0, NULL);
	pr->out_on = 0;
	pair_end(b);
}

/* The connection that asked for the pairing is given up. */
void bts_pair_cancel(struct bts *b, void *ctx)
{
	if (b->pair && b->pair->out_on && b->pair->out_ctx == ctx)
		out_cancel(b);
}

/* ---- the work ---- */

/* What keys a device has in the files, as bts_device_keys() says it. */
static void had(struct bts *b, const uint8_t addr[6], struct bts_device_keys *out)
{
	char address[18];

	bts_addr_str(address, addr);
	bts_device_keys(b, address, out);
}

/*
 * The window's program does not want the key: it is not stored, and the kernel, which has it
 * already, gets the list from the files again, with what the device had before.
 */
static void refuse(struct bts *b)
{
	struct bts_pair *pr = b->pair;
	uint8_t cp[8] = { 0 };

	pr->dirty = 0;
	/*
	 * Out of the kernel, for the kind of link it was made for, and that link ended: it is
	 * encrypted with the key that was refused. Then the list as the files have it.
	 */
	cp[7] = 1;
	if (pr->keys.n_ltk) {
		memcpy(cp, pr->keys.ltk[0].addr, 7);
		bts_mgmt_cmd(b, (unsigned)b->index, OP_UNPAIR_DEVICE, cp, sizeof(cp), NULL, 0, NULL);
	}
	if (pr->keys.has_lk) {
		memcpy(cp, pr->keys.lk.addr, 6);
		cp[6] = BDADDR_BREDR;
		bts_mgmt_cmd(b, (unsigned)b->index, OP_UNPAIR_DEVICE, cp, sizeof(cp), NULL, 0, NULL);
	}
	bts_load_keys(b);
	memset(&pr->keys, 0, sizeof(pr->keys));
}

static void store(struct bts *b)
{
	struct bts_pair *pr = b->pair;

	pr->dirty = 0;
	if (b->helped)
		bts_helper_msg("store", b->index, NULL, &pr->keys, sizeof(pr->keys));
	else
		bts_keys_store(b->run, b->key_dir, b->addr_s, &pr->keys);	/* stored: what comes next is added to the file, and a later pairing of the device starts empty */
	memset(&pr->keys, 0, sizeof(pr->keys));
}

static void tell(struct bts *b, const uint8_t addr[7], int ok)
{
	struct bts_item *it = window(b);
	struct bts_peer peer;
	char address[18];

	if (!it || !it->paired)
		return;
	bts_addr_str(address, addr);
	peer.address = address;
	peer.random = addr[6] == BDADDR_LE_RANDOM;
	it->paired(it, &peer, ok, it->user);
}

int64_t bts_pair_due(struct bts *b)
{
	struct bts_pair *pr = b->pair;
	struct bts_item *it = window(b);
	int64_t due = pr && pr->out_on && pr->out_status < 0 ? pr->out_due : 0;

	if (it && it->until > 1 && (!due || it->until < due))
		due = it->until;
	return due;
}

void bts_pair_work(struct bts *b)
{
	struct bts_pair *pr = b->pair;
	struct bts_item *it;
	int64_t now = bts_now_ms();
	int i;

	if (!pr || !pr->users)
		return;
	/* the kernel's questions: yes for the device we pair with, the window's word for another, silence otherwise */
	for (i = 0; i < pr->n_confirm; i++) {
		const uint8_t *who = pr->confirm[i];
		int yes = pr->out_on && !memcmp(who, pr->out_peer, 6);

		it = window(b);
		if (!yes && it) {
			struct bts_peer peer;
			char address[18];

			bts_addr_str(address, who);
			peer.address = address;
			peer.random = who[6] == BDADDR_LE_RANDOM;
			yes = it->allow ? !!it->allow(it, &peer, it->user) : 1;
			if (!b->pair || !b->pair->users)
				return;		/* the program has ended it from its function */
		} else if (!yes)
			continue;
		bts_mgmt_cmd(b, (unsigned)b->index, yes ? OP_USER_CONFIRM_REPLY : OP_USER_CONFIRM_NEG, who, 7, NULL, 0, NULL);
	}
	pr->n_confirm = 0;

	if (pr->dirty && (pr->keys.has_lk || pr->keys.n_ltk)) {
		const uint8_t *id = pr->keys.n_ltk ? pr->keys.ltk[0].addr : pr->keys.has_lk ? pr->keys.lk.addr : pr->keys.peer;
		uint8_t who[7];
		int yes = 1, more;

		/*
		 * One pairing's keys come one after another, and the one for the other kind of link
		 * may come after the first was stored: that is no second pairing. The program is asked
		 * once for a device while its link is up, and its answer holds for all of it.
		 */
		more = pr->asked_on && !memcmp(pr->asked, id, 6);
		memcpy(who, pr->keys.peer, 7);
		it = window(b);
		if (more)
			yes = pr->asked_yes;
		else if (it && it->store && !(pr->out_on && !memcmp(who, pr->out_peer, 6))) {
			struct bts_new_key key = { .classic = pr->keys.has_lk, .le = pr->keys.n_ltk > 0 };
			char address[18];

			bts_addr_str(address, id);
			key.address = address;
			key.random = pr->keys.n_ltk ? pr->keys.ltk[0].addr[6] == BDADDR_LE_RANDOM : 0;
			had(b, id, &key.had);
			yes = !!it->store(it, &key, it->user);
			if (!b->pair || !b->pair->users)
				return;
		}
		memcpy(pr->asked, id, 6);
		pr->asked_on = 1;
		pr->asked_yes = yes;
		if (yes)
			store(b);
		else
			refuse(b);
		if (!more) {
			tell(b, who, yes);	/* every pairing, a device's second too */
			if (!b->pair || !b->pair->users)
				return;
		}
	}
	for (i = 0; i < pr->n_failed; i++)
		if (!(pr->out_on && !memcmp(pr->failed[i], pr->out_peer, 6)))
			tell(b, pr->failed[i], 0);
	pr->n_failed = 0;

	if (pr->out_on && pr->out_status >= 0) {	/* the pairing has ended */
		void (*done)(struct bts *, void *, int) = pr->out_done;
		void *ctx = pr->out_ctx;
		int st = pr->out_status == ST_ALREADY_PAIRED ? 0 : pr->out_status;

		pr->out_on = 0;
		pair_end(b);
		done(b, ctx, st);
		return;
	}
	if (pr->out_on && now >= pr->out_due) {
		/*
		 * No end after PAIR_TRY_MS: the device has most likely lost the first packet (see
		 * channel.c). The kernel would wait 30 s. Cancel, and pair again.
		 */
		bts_mgmt_cmd(b, (unsigned)b->index, OP_CANCEL_PAIR_DEVICE, pr->out_peer, 7, NULL, 0, NULL);
		if (pr->out_tries++ < PAIR_TRIES)
			out_send(b);
		else {
			void (*done)(struct bts *, void *, int) = pr->out_done;
			void *ctx = pr->out_ctx;

			pr->out_on = 0;
			pair_end(b);
			done(b, ctx, -1);
			return;
		}
	}
	it = window(b);
	if (it && it->until > 1 && now >= it->until) {	/* the window's time is over */
		it->until = 0;
		it->state = BTS_ITEM_DOWN;
		discoverable(b, 0);
		pair_end(b);
	}
}

/* ---- the window ---- */

struct bts_item *bts_pairing_add(struct bts *b, const struct bts_pairing *p)
{
	struct bts_item *it;

	if (b->index < 0) {
		bts_fail(ENODEV, "the adapter has gone");
		return NULL;
	}
	if (window(b)) {
		bts_fail(EBUSY, "this program has a pairing window open already");
		return NULL;
	}
	it = calloc(1, sizeof(*it));
	if (!it || pair_begin(b) < 0) {
		free(it);
		return NULL;
	}
	it->b = b;
	it->kind = BTS_PAIRING;
	it->claim = -1;
	it->until = p->seconds ? bts_now_ms() + (int64_t)p->seconds * 1000 : 1;	/* 1: open, with no end */
	it->allow = p->allow;
	it->paired = p->paired;
	it->store = p->store;
	it->discoverable = p->discoverable;
	if (it->discoverable)
		discoverable(b, 1);
	it->state = BTS_ITEM_UP;
	it->told = BTS_ITEM_PENDING;
	it->next = b->items;
	b->items = it;
	b->generation++;
	bts_arm(b);
	return it;
}

void bts_pairing_remove(struct bts_item *it)
{
	if (it->until) {
		it->until = 0;
		discoverable(it->b, 0);
		pair_end(it->b);
	}
}

void bts_pair_drop(struct bts *b)
{
	if (b->pair && b->pair->out_on)
		out_cancel(b);
	free(b->pair);
	b->pair = NULL;
}

/* ---- forgetting ---- */

static int forget(struct bts *b, const char *address, int end_links);

int bts_forget(struct bts *b, const char *address)
{
	return forget(b, address, 0);
}

int bts_forget_links(struct bts *b, const char *address)
{
	return forget(b, address, 1);
}

static int forget(struct bts *b, const char *address, int end_links)
{
	uint8_t cp[8] = { 0 }, peer[6];
	char device[18];
	int type;

	if (!address || bts_addr_parse(address, peer) < 0) {
		bts_fail(EINVAL, "a device's address: AA:BB:CC:DD:EE:FF");
		return -1;
	}
	bts_addr_str(device, peer);
	memcpy(cp, peer, 6);
	/* out of the kernel, on each kind of link; the links that are up stay up unless the program asked otherwise */
	cp[7] = (uint8_t)(end_links ? 1 : 0);
	for (type = BDADDR_BREDR; b->index >= 0 && type <= BDADDR_LE_RANDOM; type++) {
		cp[6] = (uint8_t)type;
		bts_mgmt_cmd(b, (unsigned)b->index, OP_UNPAIR_DEVICE, cp, sizeof(cp), NULL, 0, NULL);
	}
	if (b->helped)
		return bts_helper_msg("forget", b->index, device, NULL, 0);
	bts_given_drop(b, device);
	return bts_keys_forget(b->run, b->key_dir, b->addr_s, device);
}
