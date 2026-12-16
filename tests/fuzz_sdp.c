// SPDX-License-Identifier: BSD-2-Clause
/* The SDP server: requests from a device that need no pairing. Input: packets (fuzz.h); the first two bytes choose the packet size the device takes. */
#include "../src/sdp.c"
#include "fuzz.h"

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
	static struct bts_sdp sdp;
	static const uint8_t serial[16] = { 0x6e, 0x40, 0x00, 0x01, 0xb5, 0xa3, 0xf3, 0x93, 0xe0, 0xa9, 0xe5, 0x0e, 0x24, 0xdc, 0xca, 0x9e };
	uint8_t req[1024], rsp[1100], d[200], *p, *s, *t;
	const uint8_t *pkt;
	uint16_t mtu;
	int n;

	if (size < 2)
		return 0;
	mtu = (uint16_t)(48 + (data[0] | data[1] << 8) % (1024 - 48 + 1));	/* what bts_sdp_work() lets through */
	data += 2;
	size -= 2;

	S = &sdp;
	n_recs = 0;
	own_records();
	/* two records as programs publish them: a class of 2 bytes and one of 16, RFCOMM, a name */
	p = d;
	s = de_seq(ATTR(p, 0x0001));
	p = de_end(s, de_uuid16(s, 0x1101));
	s = de_seq(ATTR(p, 0x0004));
	t = de_seq(s);
	t = de_end(t, de_uuid16(t, 0x0100));
	p = de_end(s, t);
	p = ATTR(p, 0x0100);
	*p++ = 0x25; *p++ = 4;
	memcpy(p, "fuzz", 4);
	p += 4;
	add_rec(0x10001, d, (size_t)(p - d));
	p = d;
	s = de_seq(ATTR(p, 0x0001));
	*s = 0x1c;
	memcpy(s + 1, serial, 16);
	p = de_end(s, s + 17);
	add_rec(0x10002, d, (size_t)(p - d));
	db_state = 12345;

	while ((n = fuzz_packet(&data, &size, &pkt, sizeof(req))) >= 0) {
		size_t len;

		memcpy(req, pkt, (size_t)n);
		memset(rsp, 0, 16);
		len = sdp_request(mtu, req, (size_t)n, rsp);
		if (5 + len > sizeof(rsp))
			abort();	/* more than bts_sdp_work() has room for */
	}
	return 0;
}
