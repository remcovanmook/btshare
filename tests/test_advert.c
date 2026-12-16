// SPDX-License-Identifier: BSD-2-Clause
/* Which advertising slot a new advertisement gets. Needs no Bluetooth. */
#include <stdio.h>

#include "../src/internal.h"

static int failed;
#define CHECK(what, cond) do { if (!(cond)) { printf("FAIL: %s\n", what); failed = 1; } else printf("ok: %s\n", what); } while (0)

static unsigned taken;	/* bit N: slot N has a claim */

static int claim(void *ctx, unsigned slot)
{
	(void)ctx;
	if (taken & 1u << slot)
		return -1;
	taken |= 1u << slot;
	return 0;
}

int main(void)
{
	static const uint8_t one[] = { 1 }, top[] = { 4, 1 };

	taken = 0;
	CHECK("the first advertisement gets the highest slot", bts_advert_pick(4, NULL, 0, claim, NULL) == 4);
	CHECK("the next one the slot below it", bts_advert_pick(4, NULL, 0, claim, NULL) == 3);
	CHECK("a slot that the kernel lists as in use is left alone", bts_advert_pick(4, one, 1, claim, NULL) == 2);
	CHECK("then there is none left", bts_advert_pick(4, one, 1, claim, NULL) == 0);
	taken = 0;
	CHECK("in use at the top: the one below", bts_advert_pick(4, top, 2, claim, NULL) == 3);
	taken = 0;
	CHECK("an adapter with one slot", bts_advert_pick(1, NULL, 0, claim, NULL) == 1 && bts_advert_pick(1, NULL, 0, claim, NULL) == 0);
	CHECK("an adapter with none", bts_advert_pick(0, NULL, 0, claim, NULL) == 0);
	return failed;
}
