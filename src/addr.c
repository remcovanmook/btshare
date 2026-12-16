// SPDX-License-Identifier: GPL-2.0-or-later
/* Bluetooth addresses: six bytes, kept least significant first, written most significant first. */
#include "internal.h"

int bts_hex(char c)
{
	return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 :
	       c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

void bts_addr_str(char out[18], const uint8_t addr[6])
{
	int i;

	for (i = 0; i < 6; i++) {
		out[3 * i] = "0123456789ABCDEF"[addr[5 - i] >> 4];
		out[3 * i + 1] = "0123456789ABCDEF"[addr[5 - i] & 15];
		out[3 * i + 2] = ':';
	}
	out[17] = 0;
}

/* "AA:BB:CC:DD:EE:FF", and nothing after it. 0, or -1. */
int bts_addr_parse(const char *s, uint8_t addr[6])
{
	int i;

	for (i = 0; i < 6; i++, s += 3) {
		if (bts_hex(s[0]) < 0 || bts_hex(s[1]) < 0 || s[2] != (i < 5 ? ':' : 0))
			return -1;
		addr[5 - i] = (uint8_t)(bts_hex(s[0]) << 4 | bts_hex(s[1]));
	}
	return 0;
}
