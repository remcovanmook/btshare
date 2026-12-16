// SPDX-License-Identifier: BSD-2-Clause
/* A scan's filter. Needs no Bluetooth. */
#include <stdio.h>

#include "../src/internal.h"

static int failed;
#define CHECK(what, cond) do { if (!(cond)) { printf("FAIL: %s\n", what); failed = 1; } else printf("ok: %s\n", what); } while (0)

int main(void)
{
	/* flags; two 16-bit service UUIDs (0x180f, 0x1234); the name "box-7" */
	static const uint8_t ad[] = { 2, 0x01, 0x06, 5, 0x03, 0x0f, 0x18, 0x34, 0x12, 6, 0x09, 'b', 'o', 'x', '-', '7' };
	static const uint8_t cut[] = { 2, 0x01, 0x06, 9, 0x09, 'b', 'o', 'x' };	/* says 9, has 4 */
	static const uint8_t u1[] = { 0x0f, 0x18 }, u2[] = { 0x34, 0x12 }, u3[] = { 0x18, 0x34 }, u4[] = { 0x99, 0x99 };

	CHECK("no filter: everything", bts_ad_match(ad, sizeof(ad), 0, NULL, 0) == 1);
	CHECK("no filter: also nothing at all", bts_ad_match(NULL, 0, 0, NULL, 0) == 1);
	CHECK("the first of a list", bts_ad_match(ad, sizeof(ad), 0x03, u1, 2) == 1);
	CHECK("the second of a list", bts_ad_match(ad, sizeof(ad), 0x03, u2, 2) == 1);
	CHECK("not in the list", bts_ad_match(ad, sizeof(ad), 0x03, u4, 2) == 0);
	CHECK("in a field of another type: no", bts_ad_match(ad, sizeof(ad), 0x02, u1, 2) == 0);
	CHECK("a part of a name", bts_ad_match(ad, sizeof(ad), 0x09, (const uint8_t *)"ox-", 3) == 1);
	CHECK("a whole name", bts_ad_match(ad, sizeof(ad), 0x09, (const uint8_t *)"box-7", 5) == 1);
	CHECK("longer than the field: no", bts_ad_match(ad, sizeof(ad), 0x09, (const uint8_t *)"box-77", 6) == 0);
	CHECK("a field that says more than there is: not read", bts_ad_match(cut, sizeof(cut), 0x09, (const uint8_t *)"box", 3) == 0);
	CHECK("bytes that straddle two UUIDs match too (the value is looked for anywhere)", bts_ad_match(ad, sizeof(ad), 0x03, u3, 2) == 1);
	return failed;
}
