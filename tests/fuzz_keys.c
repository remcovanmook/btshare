// SPDX-License-Identifier: BSD-2-Clause
/* A device's key file: bluetoothd's, or ours. Not from a device, but read by root, and by the helper. Input: the file. */
#include "../src/keys.c"
#include "fuzz.h"

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
	static const char *const groups[] = { "General", "LinkKey", "LongTermKey", "PeripheralLongTermKey", "SlaveLongTermKey", "IdentityResolvingKey" };
	static const char *const keys[] = { "Key", "Type", "Authenticated", "EncSize", "EDiv", "Rand", "AddressType" };
	char *text, out[2048], *end;
	const char *q;
	uint8_t val[16];
	size_t g, k;

	if (size >= INFO_MAX)
		return 0;	/* read_info() takes no more */
	text = malloc(size + 1);
	if (!text)
		abort();
	memcpy(text, data, size);
	text[size] = 0;
	for (g = 0; g < sizeof(groups) / sizeof(groups[0]); g++) {
		for (k = 0; k < sizeof(keys) / sizeof(keys[0]); k++) {
			info_get(text, groups[g], keys[k]);
			info_num(text, groups[g], keys[k], 16);
		}
		info_key(text, groups[g], val);
		end = carry(out, out + sizeof(out), text, groups[g]);	/* as bts_keys_store() keeps the other link's keys */
		if (end > out + sizeof(out))
			abort();
	}
	for (q = text; *q; q++)
		if (q == text || q[-1] == '\n')
			key_group(q);
	free(text);
	return 0;
}
