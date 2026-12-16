// SPDX-License-Identifier: BSD-2-Clause
/*
 * The GATT server: what a connected device sends, before any pairing. Two services of this
 * program are in the table, and the device's packets go to att_pdu() as they do from
 * holder_work(). Input: packets (fuzz.h). Between them the program notifies, as it would.
 */
#include "../src/gatt.c"
#define FUZZ_ADAPTER
#include "fuzz.h"

static struct bts adapter;
static struct bts_item *svc[2];
static int devnull;

static int on_read(struct bts_item *it, unsigned chrc, const struct bts_peer *peer, unsigned char *out, void *user)
{
	static const unsigned lens[] = { 5, 22, 100, 512 };	/* short, a packet's worth, more, the most */
	unsigned n = lens[chrc % 4];

	(void)it; (void)peer; (void)user;
	memset(out, 'a' + (int)chrc, n);
	return (int)n;
}

static int on_write(struct bts_item *it, unsigned chrc, const struct bts_peer *peer, const unsigned char *data, unsigned len, void *user)
{
	unsigned i, sum = 0;

	(void)it; (void)peer; (void)user;
	for (i = 0; i < len; i++)	/* all of it is read: the sanitizer sees what is not there */
		sum += data[i];
	return chrc == 3 && (sum & 1) ? 0x13 : 0;	/* one characteristic refuses some values */
}

static void on_subscribed(struct bts_item *it, unsigned chrc, const struct bts_peer *peer, int on, void *user)
{
	(void)it; (void)chrc; (void)peer; (void)on; (void)user;
}

static void setup(void)
{
	static const unsigned char u16[2] = { 0xfe, 0xed }, u128[16] = { 0x6e, 0x40, 0, 1, 0xb5, 0xa3, 0xf3, 0x93, 0xe0, 0xa9, 0xe5, 0x0e, 0x24, 0xdc, 0xca, 0x9e };
	static const unsigned char c0[2] = { 0x2a, 0x19 }, c1[16] = { 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16 };
	static const struct bts_chrc chrcs[] = {
		{ .uuid = c0, .uuid_len = 2, .properties = BTS_CHRC_READ | BTS_CHRC_NOTIFY },
		{ .uuid = c1, .uuid_len = 16, .properties = BTS_CHRC_READ | BTS_CHRC_WRITE | BTS_CHRC_WRITE_NO_ANSWER },
		{ .uuid = c0, .uuid_len = 2, .properties = BTS_CHRC_READ | BTS_CHRC_WRITE | BTS_CHRC_NOTIFY },
		{ .uuid = c1, .uuid_len = 16, .properties = BTS_CHRC_READ | BTS_CHRC_WRITE },
		{ .uuid = c0, .uuid_len = 2, .properties = BTS_CHRC_READ | BTS_CHRC_WRITE, .encrypted = 1 },
	};
	struct bts_gatt spec = { .uuid = u16, .uuid_len = 2, .chrcs = chrcs, .n_chrcs = 5, .read = on_read, .write = on_write, .subscribed = on_subscribed };

	fuzz_adapter(&adapter);
	svc[0] = bts_gatt_add(&adapter, &spec);
	spec.uuid = u128;
	spec.uuid_len = 16;
	spec.n_chrcs = 2;
	svc[1] = bts_gatt_add(&adapter, &spec);
	devnull = open("/dev/null", O_WRONLY | O_CLOEXEC);
	if (!svc[0] || !svc[1] || devnull < 0)
		abort();
	load_table(&adapter);
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
	struct bts *b = &adapter;
	struct g_conn *c;
	const uint8_t *pkt;
	uint8_t p[600];
	int n, turn = 0;

	if (!svc[0])
		setup();
	c = &b->gatt->conns[0];
	memset(c, 0, sizeof(*c));
	c->fd = dup(devnull);	/* what is sent to the device goes nowhere; it is no Bluetooth socket, so the link counts as not encrypted */
	c->mtu = 23;
	memcpy(c->peer, "\x11\x22\x33\x44\x55\x66\x01", 7);
	memset(b->gatt->rooms, 0, sizeof(b->gatt->rooms));

	while (b->gatt && c->fd >= 0 && (n = fuzz_packet(&data, &size, &pkt, sizeof(p))) >= 0) {
		if (!n)
			continue;	/* holder_work() reads no empty packet */
		memcpy(p, pkt, (size_t)n);
		att_pdu(b, c, p, n);
		if (turn++ & 1)
			bts_notify(svc[0], (unsigned)turn % 5, "notified", 8);
	}
	if (c->fd >= 0)
		conn_close(b, c);
	return 0;
}
