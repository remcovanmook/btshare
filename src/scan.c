// SPDX-License-Identifier: BSD-2-Clause
/*
 * Scans.
 *
 * The kernel has two ways to scan, and programs can share both:
 *
 *  - A scan filter (an "advertisement monitor") makes the adapter listen for as long as the
 *    filter exists. Any number of programs can have filters. Without a filtering adapter the
 *    kernel reports every advertisement to every program, whatever the filters say: so each scan
 *    is filtered here. A filter outlives its program, so it has a claim, monitor/<handle>.
 *  - A discovery makes the adapter ask each device for its scan response, where names often are.
 *    It ends by itself after about ten seconds. One runs at a time, a second start is refused as
 *    busy, and every program gets its results. So a scan that wants answers starts a round when
 *    none is running, and takes whatever round is running as its own. Nothing is ever stopped:
 *    another program may be waiting for the same round.
 *
 * A device is heard many times a second. A scan remembers what it reported, and reports a device
 * again when its data has changed or the scan's interval has passed. During a round a device
 * comes in two forms by turns, its advertisement alone and with its scan response: so the last
 * two forms are remembered, and only a third counts as a change.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "internal.h"

#define ROUND_MS	12000	/* a round takes 10.24 s: when no end was heard, try a start after this */
#define CLAIM_MS	500	/* a filter's claim was held by another program: try again */

/* Does the advertisement DATA have a field of TYPE with VALUE somewhere in it? */
int bts_ad_match(const uint8_t *data, size_t len, unsigned type, const uint8_t *value, size_t value_len)
{
	size_t i, k;

	if (!value_len)
		return 1;
	for (i = 0; i + 1 < len && data[i]; i += data[i] + 1u) {
		size_t fl = data[i] - 1u;

		if (i + 1 + data[i] > len)
			break;
		if (data[i + 1] != type || fl < value_len)
			continue;
		for (k = 0; k + value_len <= fl; k++)
			if (!memcmp(data + i + 2 + k, value, value_len))
				return 1;
	}
	return 0;
}

static uint32_t hash(const uint8_t *p, size_t n)
{
	uint32_t h = 2166136261u;

	while (n--)
		h = (h ^ *p++) * 16777619u;
	return h ? h : 1;
}

/* ---- the filter in the kernel ---- */

static void claim_monitor(struct bts_item *it)
{
	char dir[PATH_LEN], name[8];

	snprintf(dir, sizeof(dir), "%s/monitor", it->b->run);
	snprintf(name, sizeof(name), "%d", it->monitor);
	it->claim = bts_claim(dir, name, it->b->name);
	/* held by a program that has not yet heard that the adapter was replugged: it will let go */
	it->due = it->claim < 0 ? bts_now_ms() + CLAIM_MS : 0;
}

static void drop_monitor(struct bts_item *it, int in_kernel)
{
	uint8_t h[2] = { (uint8_t)it->monitor, (uint8_t)(it->monitor >> 8) };
	char dir[PATH_LEN], name[8];

	if (!it->monitor)
		return;
	if (in_kernel && it->b->index >= 0)
		bts_mgmt_cmd(it->b, (unsigned)it->b->index, OP_REMOVE_ADV_MONITOR, h, 2, NULL, 0, NULL);
	snprintf(dir, sizeof(dir), "%s/monitor", it->b->run);
	snprintf(name, sizeof(name), "%d", it->monitor);
	bts_release(dir, name, it->claim);
	it->claim = -1;
	it->monitor = 0;
}

/*
 * The scan's filter, for the kernel: one pattern, of AD type, offset and length, then 31 bytes.
 * It matters only on an adapter that filters by itself; there the value is looked for at the
 * start of the field only, and a scan for everything gets the advertisements that have flags.
 */
static void add_monitor(struct bts_item *it)
{
	struct bts *b = it->b;
	uint8_t cmd[1 + 3 + 31] = { 1 }, rsp[2];
	size_t n;

	if (it->monitor || b->index < 0)
		return;
	if (it->value_len) {
		cmd[1] = it->ad_type;
		cmd[3] = (uint8_t)it->value_len;
		memcpy(cmd + 4, it->value, it->value_len);
	} else {
		cmd[1] = 0x01;	/* flags */
		cmd[3] = 1;
		cmd[4] = 0x06;
	}
	if (bts_mgmt_cmd(b, (unsigned)b->index, OP_ADD_ADV_MONITOR, cmd, sizeof(cmd), rsp, 2, &n) != 0 || n < 2) {
		it->state = BTS_ITEM_DOWN;
		it->due = bts_now_ms() + ROUND_MS;
		return;
	}
	it->monitor = rsp[0] | rsp[1] << 8;
	claim_monitor(it);
	it->state = BTS_ITEM_UP;
}

/* ---- rounds of asking ---- */

static int wants_round(struct bts *b)
{
	struct bts_item *it;

	for (it = b->items; it; it = it->next)
		if (it->kind == BTS_SCAN && it->active)
			return 1;
	return 0;
}

int64_t bts_scan_due(struct bts *b)
{
	return wants_round(b) ? b->discover_due : 0;
}

static void round_start(struct bts *b)
{
	uint8_t type = 0x06;	/* LE, public and random addresses */
	int st;

	if (b->index < 0 || !(b->settings & SET_POWERED))
		return;
	st = bts_mgmt_cmd(b, (unsigned)b->index, OP_START_DISCOVERY, &type, 1, NULL, 0, NULL);
	/* busy: another program's round, which is as good; its end is heard, or the time passes */
	b->discovering = st == 0 || st == 0x0a;
	b->discover_due = bts_now_ms() + ROUND_MS;
}

/* ---- from the kernel ---- */

/* Nothing is sent from here, and no function of the program is called: bts_mgmt_event(). */
void bts_scan_event(struct bts *b, unsigned ev, const uint8_t *p, size_t n)
{
	struct bts_report *r;
	size_t len;

	if (ev == EV_DISCOVERING) {	/* type, on or off */
		if (n >= 2) {
			b->discovering = p[1];
			b->discover_due = p[1] ? bts_now_ms() + ROUND_MS : bts_now_ms();
		}
		return;
	}
	if (ev == EV_ADV_MONITOR_FOUND && n >= 2) {	/* the filter's handle, then as Device Found */
		p += 2;
		n -= 2;
	} else if (ev != EV_DEVICE_FOUND)
		return;
	/* address (6) and its type, RSSI, flags (4), the data's length (2), the data */
	if (n < 14 || p[6] == BDADDR_BREDR || !b->reports)
		return;
	len = p[12] | p[13] << 8;
	if (14 + len > n)
		return;
	if (b->n_reports == REPORTS_MAX) {	/* the program is slow, or a command is waiting: the oldest goes */
		memmove(b->reports, b->reports + 1, (REPORTS_MAX - 1) * sizeof(*r));
		b->n_reports--;
	}
	r = &b->reports[b->n_reports++];
	memcpy(r->addr, p, 7);
	r->rssi = (int8_t)p[7];
	r->flags = p[8] | p[9] << 8 | p[10] << 16 | (uint32_t)p[11] << 24;
	if (len > sizeof(r->data)) {	/* cut at a field's end */
		size_t i = 0;

		while (i < len && p[14 + i] && i + 1 + p[14 + i] <= sizeof(r->data))
			i += p[14 + i] + 1u;
		len = i;
	}
	r->len = (uint16_t)len;
	memcpy(r->data, p + 14, len);
}

/* Is this report one to pass on, for this scan? It is noted as passed on if so. */
static int fresh(struct bts_item *it, const struct bts_report *r, int64_t now)
{
	uint32_t h = hash(r->data, r->len);
	size_t i, oldest = 0;

	for (i = 0; i < sizeof(it->seen) / sizeof(it->seen[0]); i++) {
		if (it->seen[i].at && !memcmp(it->seen[i].addr, r->addr, 7)) {
			int known = it->seen[i].hash[0] == h || it->seen[i].hash[1] == h;

			if (known && (!it->repeat_ms || now - it->seen[i].at < (int64_t)it->repeat_ms))
				return 0;
			if (!known) {
				it->seen[i].hash[1] = it->seen[i].hash[0];
				it->seen[i].hash[0] = h;
			}
			it->seen[i].at = now;
			return 1;
		}
		if (it->seen[i].at < it->seen[oldest].at)
			oldest = i;
	}
	if (i == sizeof(it->seen) / sizeof(it->seen[0]))
		i = oldest;	/* a free one, else the one reported longest ago */
	memcpy(it->seen[i].addr, r->addr, 7);
	it->seen[i].hash[0] = h;
	it->seen[i].hash[1] = 0;
	it->seen[i].at = now;
	return 1;
}

/* Give the queued reports to the scans. A scan's function may add and remove items, its own too. */
void bts_scan_deliver(struct bts *b)
{
	struct bts_report r;
	struct bts_found f;
	struct bts_item *it;
	char address[18];
	int64_t now = bts_now_ms();
	unsigned gen;

	while (b->n_reports) {
		r = b->reports[0];
		memmove(b->reports, b->reports + 1, (size_t)--b->n_reports * sizeof(r));
		bts_addr_str(address, r.addr);
		f.address = address;
		f.random = r.addr[6] == BDADDR_LE_RANDOM;
		f.rssi = r.rssi;
		f.connectable = !(r.flags & 4);
		f.data = r.data;
		f.data_len = r.len;
again:
		gen = b->generation;
		for (it = b->items; it; it = it->next) {
			if (it->kind != BTS_SCAN || !it->found || it->state != BTS_ITEM_UP || it->report_gen == b->report_seq)
				continue;
			it->report_gen = b->report_seq;
			if (!bts_ad_match(r.data, r.len, it->ad_type, it->value, it->value_len) || !fresh(it, &r, now))
				continue;
			it->found(it, &f, it->user);
			if (gen != b->generation)	/* the list has changed under us */
				goto again;
		}
		b->report_seq++;
	}
}

/* What the scans want done: from bts_dispatch(). */
void bts_scan_work(struct bts *b)
{
	struct bts_item *it;
	int64_t now = bts_now_ms();

	for (it = b->items; it; it = it->next) {
		if (it->kind != BTS_SCAN)
			continue;
		if (b->index < 0 || !(b->settings & SET_POWERED)) {
			it->state = BTS_ITEM_DOWN;
			continue;
		}
		if (it->active)
			it->state = BTS_ITEM_UP;
		else if (!it->monitor && (!it->due || now >= it->due))
			add_monitor(it);
		else if (it->monitor && it->claim < 0 && it->due && now >= it->due)
			claim_monitor(it);
		else if (it->monitor)
			it->state = BTS_ITEM_UP;
	}
	if (wants_round(b) && (!b->discovering || now >= b->discover_due) && now >= b->discover_due)
		round_start(b);
}

/*
 * The adapter is another than it was. A filter does not survive the adapter's unplugging (it
 * does survive a power cycle): NEW says that it is gone from the kernel.
 */
void bts_scan_again(struct bts *b, int adapter_is_new)
{
	struct bts_item *it;

	for (it = b->items; it; it = it->next)
		if (it->kind == BTS_SCAN) {
			if (adapter_is_new)
				drop_monitor(it, 0);
			it->due = 0;
		}
	b->discovering = 0;
	b->discover_due = 0;
}

struct bts_item *bts_scan_add(struct bts *b, const struct bts_scan *s)
{
	struct bts_item *it;

	if (s->value_len > 31 || (s->value_len && !s->value)) {
		bts_fail(EMSGSIZE, "a scan's filter value: at most 31 bytes");
		return NULL;
	}
	if (!b->reports)
		b->reports = calloc(REPORTS_MAX, sizeof(*b->reports));
	it = calloc(1, sizeof(*it));
	if (!it || !b->reports) {
		free(it);
		return NULL;
	}
	it->b = b;
	it->kind = BTS_SCAN;
	it->claim = -1;
	it->active = s->active;
	it->ad_type = s->ad_type;
	it->value_len = s->value_len;
	if (s->value_len)
		memcpy(it->value, s->value, s->value_len);
	it->repeat_ms = s->repeat_ms;
	it->found = s->found;
	it->state = it->told = BTS_ITEM_PENDING;
	it->report_gen = b->report_seq - 1;
	it->next = b->items;
	b->items = it;
	b->generation++;
	bts_scan_work(b);
	bts_arm(b);
	return it;
}

void bts_scan_remove(struct bts_item *it)
{
	drop_monitor(it, 1);
	/* a round that this scan started runs out by itself: another program may be using it */
}
