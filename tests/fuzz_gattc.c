// SPDX-License-Identifier: BSD-2-Clause
/*
 * The GATT client: what the device it has connected to sends, while its table is read and after.
 * Input: packets (fuzz.h). When the table has been read, the program asks for what it found, as
 * a program would, so that the answers have something to answer.
 */
#include "../src/gattc.c"
#define FUZZ_ADAPTER
#include "fuzz.h"

static struct bts adapter;
static int devnull = -1;
static unsigned heard;

static void on_value(struct bts_gattc *g, int status, const unsigned char *data, unsigned len, void *user)
{
	unsigned i;

	(void)g; (void)user;
	for (i = 0; status == 0 && i < len; i++)	/* all of it is read: the sanitizer sees what is not there */
		heard += data[i];
}

static void on_done(struct bts_gattc *g, int status, void *user)
{
	(void)g; (void)status; (void)user;
}

static void on_notified(struct bts_gattc *g, unsigned handle, const unsigned char *data, unsigned len, void *user)
{
	on_value(g, 0, data, len, user);
	heard += handle;
}

static void on_connected(struct bts *b, struct bts_gattc *g, void *user)
{
	static const unsigned char value[300] = { 1, 2, 3 };
	const struct bts_gattc_chrc *chrcs;
	const struct bts_gattc_desc *descs;
	unsigned n, i;

	(void)b; (void)user;
	if (!g)
		return;
	n = bts_gattc_table(g, &chrcs);
	for (i = 0; i < n && i < 4; i++) {
		bts_gattc_read(g, chrcs[i].handle, on_value, NULL);
		bts_gattc_write(g, chrcs[i].handle, value, i & 1 ? 300 : 3, 1, on_done, NULL);	/* in one packet, and in parts */
		bts_gattc_write(g, chrcs[i].handle, value, 3, 0, NULL, NULL);
		bts_gattc_subscribe(g, chrcs[i].handle, 1, on_done, NULL);
	}
	n = bts_gattc_descriptors(g, &descs);
	heard += n + bts_gattc_mtu(g);
}

static void on_disconnected(struct bts_gattc *g, void *user)
{
	(void)g; (void)user;
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
	struct bts *b = &adapter;
	struct bts_gattc *g;
	const uint8_t *pkt;
	uint8_t p[600];
	int n;

	if (devnull < 0) {
		fuzz_adapter(b);
		devnull = open("/dev/null", O_WRONLY | O_CLOEXEC);
		if (devnull < 0)
			abort();
	}
	g = calloc(1, sizeof(*g));
	if (!g)
		abort();
	g->b = b;
	g->fd = dup(devnull);	/* what is sent to the device goes nowhere */
	g->mtu = 23;
	g->connected = on_connected;
	g->disconnected = on_disconnected;
	g->notified = on_notified;
	strcpy(g->address, "11:22:33:44:55:66");
	g->phase = P_MTU;	/* as bts_gattc_work() leaves it when it has asked for the packet size */
	g->tries = 1;

	while (!g->gone && !g->closed && (n = fuzz_packet(&data, &size, &pkt, sizeof(p))) >= 0) {
		if (!n)
			continue;	/* an empty read is the end of the connection, not a packet */
		memcpy(p, pkt, (size_t)n);
		packet(g, p, (size_t)n);
		if (!g->gone && !g->closed && g->phase == P_READY)
			send_next(g);
	}
	end(b, g);	/* tells the program, and frees what was asked and not answered */
	return 0;
}
