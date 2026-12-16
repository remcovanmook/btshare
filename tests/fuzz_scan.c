// SPDX-License-Identifier: BSD-2-Clause
/*
 * Scanning: the advertisements of every device in range, as the kernel reports them. Input: one
 * byte for the field a scan looks for, one for its value's length, the value, then the kernel's
 * event (Device Found) as packets (fuzz.h).
 */
#include "../src/scan.c"
#include "fuzz.h"

static unsigned heard;

static void found(struct bts_item *it, const struct bts_found *f, void *user)
{
	unsigned i, sum = 0;

	(void)it; (void)user;
	for (i = 0; i < f->data_len; i++)	/* all of it is read: the sanitizer sees what is not there */
		sum += f->data[i];
	heard += sum + (unsigned)strlen(f->address);
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
	static struct bts_report reports[REPORTS_MAX];
	struct bts_item it;
	struct bts b;
	const uint8_t *pkt;
	int n;

	if (size < 2)
		return 0;
	memset(&b, 0, sizeof(b));
	memset(&it, 0, sizeof(it));
	b.reports = reports;
	b.items = &it;
	it.b = &b;
	it.kind = BTS_SCAN;
	it.state = BTS_ITEM_UP;
	it.found = found;
	it.ad_type = data[0];
	it.value_len = data[1] % (sizeof(it.value) + 1);
	data += 2;
	size -= 2;
	if (it.value_len > size)
		it.value_len = (unsigned)size;
	memcpy(it.value, data, it.value_len);
	data += it.value_len;
	size -= it.value_len;

	while ((n = fuzz_packet(&data, &size, &pkt, 600)) >= 0) {
		uint8_t *copy = malloc((size_t)n + 1);	/* its own piece of memory: a read past its end is seen */

		if (!copy)
			abort();
		memcpy(copy, pkt, (size_t)n);
		bts_ad_match(copy, (size_t)n, it.ad_type, it.value, it.value_len);
		bts_scan_event(&b, n & 1 ? EV_DEVICE_FOUND : EV_ADV_MONITOR_FOUND, copy, (size_t)n);
		free(copy);
		b.report_seq++;
		bts_scan_deliver(&b);
	}
	return 0;
}
