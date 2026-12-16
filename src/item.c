// SPDX-License-Identifier: BSD-2-Clause
/*
 * Items: add and remove, for every kind, and the timer that wakes bts_dispatch() for them.
 *
 * A program that uses only some of the kinds can leave the others out of its build: compile the
 * library with BTS_NO_ADVERT, BTS_NO_SCAN, BTS_NO_LISTEN (listeners, and with them SDP),
 * BTS_NO_PAIRING, BTS_NO_GATT or BTS_NO_GATT_CLIENT, and without the files of those kinds
 * (internal.h).
 */
#define _GNU_SOURCE
#include <errno.h>
#include <stdlib.h>
#include <sys/timerfd.h>

#include "internal.h"

/* Wake bts_dispatch() when the first item, or the next round of a scan, is due. */
void bts_arm(struct bts *b)
{
	struct itimerspec t = { 0 };
	struct bts_item *it;
	int64_t first = bts_scan_due(b), now = bts_now_ms(), due = bts_connect_due(b);

	if (due && (!first || due < first))
		first = due;
	due = bts_pair_due(b);
	if (due && (!first || due < first))
		first = due;
	due = bts_use_due(b);
	if (due && (!first || due < first))
		first = due;
	due = bts_sdp_due(b);
	if (due && (!first || due < first))
		first = due;
	due = bts_gatt_due(b);
	if (due && (!first || due < first))
		first = due;
	due = bts_gattc_due(b);
	if (due && (!first || due < first))
		first = due;

	for (it = b->items; it; it = it->next)
		if (it->due && (!first || it->due < first))
			first = it->due;
	if (first) {
		int64_t in = first > now ? first - now : 1;

		t.it_value.tv_sec = in / 1000;
		t.it_value.tv_nsec = (long)(in % 1000) * 1000000L;
	}
	timerfd_settime(b->timer, 0, &t, NULL);
}

/* ---- add and remove, for every kind ---- */

struct bts_item *bts_add(struct bts *b, const struct bts_spec *spec)
{
	struct bts_item *it = NULL;

	if (spec && spec->kind == BTS_ADVERT)
		it = bts_advert_add(b, &spec->advert);
	else if (spec && spec->kind == BTS_SCAN)
		it = bts_scan_add(b, &spec->scan);
	else if (spec && spec->kind == BTS_LISTEN)
		it = bts_listen_add(b, &spec->listen);
	else if (spec && spec->kind == BTS_PAIRING)
		it = bts_pairing_add(b, &spec->pairing);
	else if (spec && spec->kind == BTS_GATT_SERVICE)
		it = bts_gatt_add(b, &spec->gatt);
	else if (spec && spec->kind == BTS_RECORD)
		it = bts_record_add(b, &spec->record);
	else
		bts_fail(EINVAL, "no such kind of thing to add");
	if (!it && errno == ENOSYS)
		bts_fail(ENOSYS, "this program was built without that kind of thing");
	if (it) {
		it->notice = spec->notice;
		it->user = spec->user;
		bts_arm(b);	/* what it wants done next: bts_dispatch() is woken for it */
	}
	return it;
}

void bts_remove(struct bts_item *it)
{
	struct bts_item **at;

	if (!it)
		return;
	for (at = &it->b->items; *at && *at != it; at = &(*at)->next)
		;
	if (*at)
		*at = it->next;
	it->b->generation++;
	if (it->kind == BTS_ADVERT)
		bts_advert_remove(it);
	else if (it->kind == BTS_SCAN)
		bts_scan_remove(it);
	else if (it->kind == BTS_LISTEN || it->kind == BTS_RECORD)
		bts_listen_remove(it);
	else if (it->kind == BTS_PAIRING)
		bts_pairing_remove(it);
	else if (it->kind == BTS_GATT_SERVICE)
		bts_gatt_remove(it);
	bts_arm(it->b);
	free(it);
}

enum bts_item_state bts_state(const struct bts_item *it)
{
	return it->state;
}
