// SPDX-License-Identifier: BSD-2-Clause
/*
 * btshare: a small tool around the library.
 *
 *   btshare join NAME [ADAPTER]   join the adapter and stay until interrupted
 *   btshare advertise NAME ADAPTER LOCALNAME [connectable]
 *                                 join, and advertise under LOCALNAME until interrupted
 *   btshare scan NAME ADAPTER [active] [UUID128]
 *                                 join, and print the devices heard, until interrupted;
 *                                 with a UUID only those that advertise that service
 *   btshare listen NAME ADAPTER l2cap|rfcomm [NUMBER]
 *                                 join, listen, and send back what each connection sends;
 *                                 over LE with a connectable advertisement "share-NAME"
 *   btshare connect NAME ADAPTER ADDRESS l2cap|rfcomm|gatt NUMBER [encrypted] [pair] [random]
 *                                 join, connect, and pass lines between the terminal and the channel
 *   btshare gatt NAME ADAPTER UUID16 [each] [encrypted]
 *                                 join, and offer a GATT service with that UUID (four hex digits):
 *                                 a value to read and write, and one that counts every second;
 *                                 "each": every device gets a count of its own, with its address;
 *                                 "encrypted": only over an encrypted link, so a device has to pair
 *   btshare gattc NAME ADAPTER ADDRESS [encrypted] [pair] [random] [long]
 *                                 join, connect to a device's GATT server, print what it has, read
 *                                 what can be read, and print its notifications for a few seconds
 *   btshare pairing NAME ADAPTER [SECONDS] [discoverable] [once]
 *                                 join, and let devices pair with this machine, with a
 *                                 connectable advertisement "share-NAME"
 *                                 "discoverable": classic devices can find the adapter meanwhile;
 *                                 "once": a device that has a key already is not given a new one
 *   btshare forget NAME ADAPTER ADDRESS [links]
 *                                 remove the pairing with a device; "links": and end its links
 *   btshare keys NAME ADAPTER ADDRESS
 *                                 what keys a device has
 *   btshare use NAME ADAPTER ADDRESS classic|le SECONDS
 *                                 record a use of the device for that long, as a program with a
 *                                 socket of its own does; the link is ended after it if nobody
 *                                 else uses the device
 *   btshare interval NAME ADAPTER MIN MAX
 *                                 join, and want that LE connection interval (in ms) until interrupted
 *   btshare status                who has joined which adapter, and what they have claimed
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/signalfd.h>
#include <time.h>
#include <unistd.h>

#include "../src/internal.h"

static void adapter_event(struct bts *b, enum bts_adapter_state state, void *user)
{
	static const char *const what[] = { "has gone", "is back", "was switched off", "was switched on" };

	(void)user;
	printf("adapter %s %s\n", bts_adapter(b), what[state]);
	fflush(stdout);
}

static void item_notice(struct bts_item *item, enum bts_item_state state, void *user)
{
	static const char *const what[] = { "asked for", "up", "down" };

	(void)item;
	printf("advertisement %s: %s\n", (const char *)user, what[state]);
	fflush(stdout);
}

static void found(struct bts_item *item, const struct bts_found *d, void *user)
{
	char name[64] = "";
	unsigned i;

	(void)item;
	(void)user;
	for (i = 0; i + 1 < d->data_len && d->data[i]; i += d->data[i] + 1u)
		if ((d->data[i + 1] == 0x08 || d->data[i + 1] == 0x09) && i + 1 + d->data[i] <= d->data_len) {
			unsigned k, n = d->data[i] - 1u < sizeof(name) - 1 ? d->data[i] - 1u : sizeof(name) - 1;

			for (k = 0; k < n; k++)	/* a device's words, on our terminal */
				name[k] = d->data[i + 2 + k] < 0x20 || d->data[i + 2 + k] == 0x7f ? '?' : (char)d->data[i + 2 + k];
			name[n] = 0;
		}
	printf("%s %s %4d dBm  %s\n", d->address, d->random ? "random" : "public", d->rssi, name);
	fflush(stdout);
}

static void scan_notice(struct bts_item *item, enum bts_item_state state, void *user)
{
	static const char *const what[] = { "asked for", "up", "down" };

	(void)item;
	(void)user;
	printf("scan: %s\n", what[state]);
	fflush(stdout);
}

/* A 128-bit UUID as it is in an advertisement: the last byte first. */
static int uuid_parse(const char *s, uint8_t out[16])
{
	int n = 0, hi = -1;

	for (; *s; s++) {
		int v = *s >= '0' && *s <= '9' ? *s - '0' : *s >= 'a' && *s <= 'f' ? *s - 'a' + 10 : *s >= 'A' && *s <= 'F' ? *s - 'A' + 10 : -1;

		if (*s == '-')
			continue;
		if (v < 0 || n == 16)
			return -1;
		if (hi < 0)
			hi = v;
		else {
			out[15 - n++] = (uint8_t)(hi << 4 | v);
			hi = -1;
		}
	}
	return n == 16 && hi < 0 ? 0 : -1;
}

static int join(const char *name, const char *adapter, const char *local, int connectable, int scan, const char *uuid)
{
	static const struct bts_events events = { .adapter = adapter_event };
	struct bts_config c = { .name = name, .adapter = adapter, .events = &events,
				.run_dir = getenv("BTSHARE_RUN"), .key_dir = getenv("BTSHARE_KEYS") };
	struct bts *b = bts_join(&c);
	struct pollfd p[2];
	sigset_t set;

	if (!b) {
		fprintf(stderr, "btshare: %s\n", bts_why());
		return 1;
	}
	printf("joined adapter %s (hci%d) as %s; keys loaded for %d device%s\n", bts_adapter(b), bts_index(b), name,
	       bts_keys(b), bts_keys(b) == 1 ? "" : "s");
	fflush(stdout);
	if (local) {
		uint8_t ad[31];
		size_t n = strlen(local) > 26 ? 26 : strlen(local);
		struct bts_spec spec = { .kind = BTS_ADVERT, .notice = item_notice, .user = (void *)local,
					 .advert = { .data = ad, .data_len = (unsigned)n + 2, .connectable = connectable,
						     .discoverable = connectable, .min_ms = 100, .max_ms = 150 } };

		ad[0] = (uint8_t)(n + 1);
		ad[1] = 0x09;	/* the complete local name */
		memcpy(ad + 2, local, n);
		if (!bts_add(b, &spec)) {
			fprintf(stderr, "btshare: %s\n", bts_why());
			bts_leave(b);
			return 1;
		}
	}
	if (scan) {
		uint8_t u[16];
		struct bts_spec spec = { .kind = BTS_SCAN, .notice = scan_notice,
					 .scan = { .active = scan == 2, .found = found } };

		if (uuid && uuid_parse(uuid, u) < 0) {
			fprintf(stderr, "btshare: %s: not a 128-bit UUID\n", uuid);
			bts_leave(b);
			return 2;
		}
		if (uuid) {
			spec.scan.ad_type = 0x07;	/* the complete list of 128-bit service UUIDs */
			spec.scan.value = u;
			spec.scan.value_len = 16;
		}
		if (!bts_add(b, &spec)) {
			fprintf(stderr, "btshare: %s\n", bts_why());
			bts_leave(b);
			return 1;
		}
	}
	sigemptyset(&set);
	sigaddset(&set, SIGINT);
	sigaddset(&set, SIGTERM);
	sigprocmask(SIG_BLOCK, &set, NULL);
	p[0] = (struct pollfd){ .fd = bts_fd(b), .events = POLLIN };
	p[1] = (struct pollfd){ .fd = signalfd(-1, &set, SFD_CLOEXEC), .events = POLLIN };
	while (poll(p, 2, -1) >= 0 && !p[1].revents)
		if (p[0].revents && bts_dispatch(b) < 0)
			break;
	bts_leave(b);
	printf("left\n");
	return 0;
}

static void list(const char *run, const char *adapter, const char *sub, const char *what)
{
	char dir[512], path[1024], owner[64];
	struct dirent *e;
	DIR *d;

	snprintf(dir, sizeof(dir), "%s/%s/%s", run, adapter, sub);
	d = opendir(dir);
	if (!d)
		return;
	while ((e = readdir(d))) {
		FILE *f = NULL;
		int fd;

		if (e->d_name[0] == '.')
			continue;
		snprintf(path, sizeof(path), "%s/%s", dir, e->d_name);
		owner[0] = 0;
		/* as the library opens them: no link is followed, and a named pipe is not waited for */
		fd = strcmp(sub, "sdp") ? open(path, CLAIM_OPEN) : -1;
		if (fd >= 0 && !(f = fdopen(fd, "r")))
			close(fd);
		if (f) {
			if (fgets(owner, sizeof(owner), f))
				owner[strcspn(owner, "\n")] = 0;
			fclose(f);
		} else	/* a record's file is the record: its name begins with its program's */
			snprintf(owner, sizeof(owner), "%.*s", (int)strcspn(e->d_name, "."), e->d_name);
		printf("  %-8s %-12s %-16s %s\n", what, e->d_name, owner, bts_claim_alive(path) ? "" : "(its program has gone)");
	}
	closedir(d);
}

static int status(void)
{
	const char *run = getenv("BTSHARE_RUN") ? getenv("BTSHARE_RUN") : "/run/btshare";
	struct dirent *e;
	DIR *d = opendir(run);

	if (!d) {
		printf("no program has joined an adapter (%s: %s)\n", run, strerror(errno));
		return 0;
	}
	while ((e = readdir(d))) {
		if (strlen(e->d_name) != 17)
			continue;
		printf("adapter %s\n", e->d_name);
		list(run, e->d_name, "member", "member");
		list(run, e->d_name, "adv", "advert");
		list(run, e->d_name, "monitor", "scan");
		list(run, e->d_name, "sdp", "service");
		list(run, e->d_name, "gatt", "gatt");
	}
	closedir(d);
	return 0;
}

static struct bts *joined(const char *name, const char *adapter)
{
	static const struct bts_events events = { .adapter = adapter_event };
	struct bts_config c = { .name = name, .adapter = adapter, .events = &events,
				.run_dir = getenv("BTSHARE_RUN"), .key_dir = getenv("BTSHARE_KEYS") };
	struct bts *b = bts_join(&c);

	if (!b)
		fprintf(stderr, "btshare: %s\n", bts_why());
	return b;
}

static int stop_fd(void)
{
	sigset_t set;

	sigemptyset(&set);
	sigaddset(&set, SIGINT);
	sigaddset(&set, SIGTERM);
	sigprocmask(SIG_BLOCK, &set, NULL);
	return signalfd(-1, &set, SFD_CLOEXEC);
}

static enum bts_transport transport_of(const char *s)
{
	return !strcmp(s, "l2cap") ? BTS_L2CAP : !strcmp(s, "rfcomm") ? BTS_RFCOMM : !strcmp(s, "gatt") ? BTS_GATT : 0;
}

#define MAX_CONNS	8
static struct pollfd conns[2 + MAX_CONNS];
static int n_conns;

static void accepted(struct bts_item *item, int fd, const struct bts_peer *peer, void *user)
{
	(void)item;
	(void)user;
	printf("connection from %s%s\n", peer->address, n_conns == MAX_CONNS ? ": too many, closed" : "");
	fflush(stdout);
	if (n_conns == MAX_CONNS) {
		close(fd);
		return;
	}
	conns[2 + n_conns++] = (struct pollfd){ .fd = fd, .events = POLLIN };
}

static void was_paired(struct bts_item *item, const struct bts_peer *peer, int ok, void *user)
{
	(void)item;
	(void)user;
	printf("%s %s\n", peer->address, ok ? "has paired" : "failed to pair, or was refused");
	fflush(stdout);
}

static void print_key(const char *what, const struct bts_key *k)
{
	if (!k->present)
		printf("  %s: no key\n", what);
	else
		printf("  %s: a key of %u bytes%s%s\n", what, k->size, k->secure_connections ? ", Secure Connections" : "",
		       k->authenticated ? ", authenticated" : ", not authenticated");
}

static int store_once;

static int may_store(struct bts_item *item, const struct bts_new_key *key, void *user)
{
	int had = (key->classic && key->had.classic.present) || (key->le && key->had.le.present) ||
		  key->had.classic.present || key->had.le.present;

	(void)item;
	(void)user;
	printf("%s: a new key for %s%s%s; it had: classic %s, LE %s%s\n", key->address, key->classic ? "classic" : "",
	       key->classic && key->le ? " and " : "", key->le ? "LE" : "", key->had.classic.present ? "yes" : "no",
	       key->had.le.present ? "yes" : "no", store_once && had ? ": refused" : "");
	fflush(stdout);
	return !(store_once && had);
}

static void share_advert(struct bts *b, const char *name)
{
	uint8_t ad[31];
	char local[40];
	struct bts_spec adv = { .kind = BTS_ADVERT, .advert = { .data = ad, .connectable = 1, .discoverable = 1,
				.min_ms = 100, .max_ms = 150 } };
	size_t n = (size_t)snprintf(local, sizeof(local), "share-%.19s", name);

	ad[0] = (uint8_t)(n + 1);
	ad[1] = 0x09;
	memcpy(ad + 2, local, n);
	adv.advert.data_len = (unsigned)n + 2;
	if (!bts_add(b, &adv))
		fprintf(stderr, "btshare: no advertisement: %s\n", bts_why());
}

static char gatt_value[600];
static int gatt_subscribers, gatt_each;
static unsigned gatt_len;
static struct { char address[18]; int random; unsigned count; } gatt_subs[8];

static int gatt_read(struct bts_item *item, unsigned chrc, const struct bts_peer *peer, unsigned char *out, void *user)
{
	(void)item;
	(void)user;
	if (chrc != 0)
		return -1;
	printf("%s reads the value\n", peer->address);
	fflush(stdout);
	memcpy(out, gatt_value, gatt_len);
	return (int)gatt_len;
}

static int gatt_write(struct bts_item *item, unsigned chrc, const struct bts_peer *peer, const unsigned char *data, unsigned len, void *user)
{
	(void)item;
	(void)user;
	if (chrc != 0 || len >= sizeof(gatt_value))
		return -1;
	memcpy(gatt_value, data, len);
	gatt_value[len] = 0;
	gatt_len = len;
	printf("%s writes the value: %u bytes\n", peer->address, len);
	fflush(stdout);
	return 0;
}

static void gatt_subscribed(struct bts_item *item, unsigned chrc, const struct bts_peer *peer, int on, void *user)
{
	int i, at = -1;

	(void)user;

	gatt_subscribers += on ? 1 : gatt_subscribers ? -1 : 0;
	for (i = 0; i < 8; i++) {
		if (!strcmp(gatt_subs[i].address, peer->address))
			at = i;
		else if (!gatt_subs[i].address[0] && at < 0)
			at = i;
	}
	if (at >= 0) {
		snprintf(gatt_subs[at].address, sizeof(gatt_subs[at].address), "%s", on ? peer->address : "");
		gatt_subs[at].random = peer->random;
		gatt_subs[at].count = 0;
	}
	printf("%s %s the counter", peer->address, on ? "subscribes to" : "no longer wants");
	if (on)
		printf(" (a notification to it holds %u bytes)", bts_notify_room(item, chrc, peer));
	printf("\n");
	fflush(stdout);
}

static int cmd_gatt(const char *name, const char *adapter, const char *uuid16, int each, int encrypted)
{
	int i;

	unsigned u = (unsigned)strtoul(uuid16, NULL, 16), count = 0;
	unsigned char su[2] = { (unsigned char)(u >> 8), (unsigned char)u }, c0[2] = { su[0], (unsigned char)(su[1] + 1) },
		      c1[2] = { su[0], (unsigned char)(su[1] + 2) };
	struct bts_chrc chrcs[2] = { { .uuid = c0, .uuid_len = 2, .properties = BTS_CHRC_READ | BTS_CHRC_WRITE },
				     { .uuid = c1, .uuid_len = 2, .properties = BTS_CHRC_NOTIFY } };
	struct bts_spec spec = { .kind = BTS_GATT_SERVICE, .gatt = { .uuid = su, .uuid_len = 2, .chrcs = chrcs, .n_chrcs = 2,
				 .read = gatt_read, .write = gatt_write, .subscribed = gatt_subscribed } };
	struct bts *b = joined(name, adapter);
	struct bts_item *svc;
	struct pollfd p[2];
	char text[40];

	if (!b)
		return 1;
	gatt_each = each;
	chrcs[0].encrypted = chrcs[1].encrypted = encrypted;
	gatt_len = (unsigned)snprintf(gatt_value, sizeof(gatt_value), "hello from %s", name);
	svc = bts_add(b, &spec);
	if (!svc) {
		fprintf(stderr, "btshare: %s\n", bts_why());
		bts_leave(b);
		return 1;
	}
	printf("GATT service %04x\n", u);
	fflush(stdout);
	share_advert(b, name);
	p[0] = (struct pollfd){ .fd = bts_fd(b), .events = POLLIN };
	p[1] = (struct pollfd){ .fd = stop_fd(), .events = POLLIN };
	while (poll(p, 2, 1000) >= 0 && !p[1].revents) {
		if (p[0].revents && bts_dispatch(b) < 0)
			break;
		if (!p[0].revents && gatt_subscribers && !gatt_each)
			bts_notify(svc, 1, text, (unsigned)snprintf(text, sizeof(text), "%s %u", name, ++count));
		for (i = 0; !p[0].revents && gatt_each && i < 8; i++) {
			struct bts_peer peer = { .address = gatt_subs[i].address, .random = gatt_subs[i].random };

			if (gatt_subs[i].address[0] &&
			    bts_notify_to(svc, 1, &peer, text, (unsigned)snprintf(text, sizeof(text), "%s %u", gatt_subs[i].address + 12,
										   ++gatt_subs[i].count)) < 0)
				printf("%s: %s\n", gatt_subs[i].address, bts_why());
		}
	}
	bts_leave(b);
	printf("left\n");
	return 0;
}

static int gattc_state;	/* 0: connecting; 1: connected; -1: failed or gone */
static struct bts_gattc *gattc;

static void print_uuid(const unsigned char *u, unsigned n)
{
	unsigned i;

	for (i = 0; i < n; i++)
		printf("%s%02x", n == 16 && (i == 4 || i == 6 || i == 8 || i == 10) ? "-" : "", u[i]);
}

static void gattc_read_done(struct bts_gattc *g, int status, const unsigned char *data, unsigned len, void *user)
{
	const struct bts_gattc_chrc *c = user;
	unsigned i;

	(void)g;
	printf("  read ");
	print_uuid(c->uuid, c->uuid_len);
	if (status) {
		printf(": refused (%s%#x)\n", status < 0 ? "the connection has gone, " : "", status < 0 ? 0 : status);
		return;
	}
	printf(": %u bytes: ", len);
	for (i = 0; i < len && i < 40; i++)
		printf(data[i] >= 0x20 && data[i] < 0x7f ? "%c" : "\\x%02x", data[i]);
	printf("%s\n", len > 40 ? "..." : "");
	fflush(stdout);
}

static void gattc_notified(struct bts_gattc *g, unsigned handle, const unsigned char *data, unsigned len, void *user)
{
	(void)g;
	(void)user;
	printf("  notification from handle %#06x: %u bytes: %.*s\n", handle, len, (int)(len > 40 ? 40 : len), (const char *)data);
	fflush(stdout);
}

static void gattc_gone(struct bts_gattc *g, void *user)
{
	(void)g;
	(void)user;
	printf("the device has disconnected\n");
	gattc_state = -1;
	gattc = NULL;
}

static int gattc_long;
static unsigned char long_value[400];

static void long_read(struct bts_gattc *g, int status, const unsigned char *data, unsigned len, void *user)
{
	(void)g;
	(void)user;
	if (status)
		printf("  the long value was not read back (%#x)\n", status < 0 ? 0 : status);
	else
		printf("  the long value read back: %u bytes, %s\n", len,
		       len == sizeof(long_value) && !memcmp(data, long_value, len) ? "the same" : "NOT the same");
	fflush(stdout);
}

static void long_written(struct bts_gattc *g, int status, void *user)
{
	const struct bts_gattc_chrc *c = user;

	if (status) {
		printf("  the long write was refused (%#x)\n", status < 0 ? 0 : status);
		fflush(stdout);
		return;
	}
	printf("  wrote %u bytes in parts\n", (unsigned)sizeof(long_value));
	bts_gattc_read(g, c->handle, long_read, NULL);
}

static void gattc_connected(struct bts *b, struct bts_gattc *g, void *user)
{
	const struct bts_gattc_chrc *c;
	const struct bts_gattc_desc *d;
	unsigned n, nd, i;

	(void)b;
	(void)user;
	if (!g) {
		fprintf(stderr, "btshare: %s\n", bts_why());
		gattc_state = -1;
		return;
	}
	gattc = g;
	gattc_state = 1;
	n = bts_gattc_table(g, &c);
	printf("connected, packets of %u bytes; %u characteristics:\n", bts_gattc_mtu(g), n);
	for (i = 0; i < n; i++) {
		printf("  %#06x  service ", c[i].handle);
		print_uuid(c[i].service, c[i].service_len);
		printf("  characteristic ");
		print_uuid(c[i].uuid, c[i].uuid_len);
		printf(" %s%s%s%s\n", c[i].properties & BTS_CHRC_READ ? " read" : "", c[i].properties & BTS_CHRC_WRITE ? " write" : "",
		       c[i].properties & BTS_CHRC_WRITE_NO_ANSWER ? " write-without-answer" : "",
		       c[i].properties & (BTS_CHRC_NOTIFY | 0x20) ? " notify" : "");
	}
	nd = bts_gattc_descriptors(g, &d);
	for (i = 0; i < nd; i++) {
		printf("  %#06x  descriptor ", d[i].handle);
		print_uuid(d[i].uuid, d[i].uuid_len);
		printf(" of %#06x\n", d[i].characteristic);
	}
	for (i = 0; gattc_long && i < n; i++)	/* a value longer than a packet, to a characteristic that can be read back */
		if ((c[i].properties & BTS_CHRC_READ) && (c[i].properties & BTS_CHRC_WRITE) &&
		    !(c[i].service_len == 2 && c[i].service[0] == 0x18 && c[i].service[1] <= 0x01)) {
			unsigned k;

			for (k = 0; k < sizeof(long_value); k++)
				long_value[k] = (unsigned char)('a' + k % 26);
			if (bts_gattc_write(g, c[i].handle, long_value, sizeof(long_value), 1, long_written, (void *)&c[i]) < 0)
				printf("  the long write: %s\n", bts_why());
			fflush(stdout);
			return;
		}
	for (i = 0; i < n; i++) {
		if (c[i].properties & BTS_CHRC_READ)
			bts_gattc_read(g, c[i].handle, gattc_read_done, (void *)&c[i]);
		if (c[i].properties & (BTS_CHRC_NOTIFY | 0x20))
			bts_gattc_subscribe(g, c[i].handle, 1, NULL, NULL);
	}
	fflush(stdout);
}

static int cmd_gattc(int argc, char **argv)
{
	struct bts_gatt_target t = { .address = argv[4], .connected = gattc_connected, .disconnected = gattc_gone, .notified = gattc_notified };
	struct pollfd p[2];
	struct bts *b;
	time_t end = 0;
	int i;

	for (i = 5; i < argc; i++) {
		if (!strcmp(argv[i], "encrypted"))
			t.security = BTS_SEC_ENCRYPTED;
		else if (!strcmp(argv[i], "pair"))
			t.pair = 1;
		else if (!strcmp(argv[i], "random"))
			t.random = 1;
		else if (!strcmp(argv[i], "long"))
			gattc_long = 1;
		else
			return 2;
	}
	b = joined(argv[2], argv[3]);
	if (!b)
		return 1;
	if (bts_gatt_connect(b, &t) < 0) {
		fprintf(stderr, "btshare: %s\n", bts_why());
		bts_leave(b);
		return 1;
	}
	p[0] = (struct pollfd){ .fd = bts_fd(b), .events = POLLIN };
	p[1] = (struct pollfd){ .fd = stop_fd(), .events = POLLIN };
	/* until it is connected, then six seconds for the answers and the notifications */
	while (gattc_state >= 0 && poll(p, 2, 500) >= 0 && !p[1].revents) {
		if (p[0].revents && bts_dispatch(b) < 0)
			break;
		if (gattc_state == 1 && !end)
			end = time(NULL) + 6;
		if (end && time(NULL) >= end)
			break;
	}
	if (gattc)
		bts_gattc_close(gattc);
	bts_leave(b);
	return gattc_state == 1 || end ? 0 : 1;
}

static int cmd_pairing(const char *name, const char *adapter, const char *seconds, int discoverable, int once)
{
	struct bts *b = joined(name, adapter);
	struct bts_spec spec = { .kind = BTS_PAIRING, .notice = scan_notice,
				 .pairing = { .seconds = seconds ? (unsigned)strtoul(seconds, NULL, 0) : 0, .paired = was_paired,
					      .discoverable = discoverable, .store = may_store } };
	struct pollfd p[2];
	struct bts_item *w;

	if (!b)
		return 1;
	store_once = once;
	w = bts_add(b, &spec);
	if (!w) {
		fprintf(stderr, "btshare: %s\n", bts_why());
		bts_leave(b);
		return 1;
	}
	printf("devices can pair now\n");
	fflush(stdout);
	share_advert(b, name);
	p[0] = (struct pollfd){ .fd = bts_fd(b), .events = POLLIN };
	p[1] = (struct pollfd){ .fd = stop_fd(), .events = POLLIN };
	while (poll(p, 2, -1) >= 0 && !p[1].revents && bts_state(w) != BTS_ITEM_DOWN)
		if (p[0].revents && bts_dispatch(b) < 0)
			break;
	bts_leave(b);
	printf("the window is closed\n");
	return 0;
}

static int cmd_keys(const char *name, const char *adapter, const char *address)
{
	struct bts *b = joined(name, adapter);
	struct bts_device_keys k;
	int r;

	if (!b)
		return 1;
	r = bts_device_keys(b, address, &k);
	if (r < 0)
		fprintf(stderr, "btshare: %s\n", bts_why());
	else {
		printf("%s\n", address);
		print_key("classic", &k.classic);
		print_key("LE", &k.le);
	}
	bts_leave(b);
	return r < 0;
}

static int cmd_use(const char *name, const char *adapter, const char *address, int classic, const char *seconds)
{
	struct bts *b = joined(name, adapter);
	struct bts_peer peer = { .address = address };
	struct pollfd p[2];
	struct bts_use *u;
	time_t end = time(NULL) + (time_t)strtoul(seconds, NULL, 0);

	if (!b)
		return 1;
	u = bts_use(b, &peer, classic);
	if (!u) {
		fprintf(stderr, "btshare: %s\n", bts_why());
		bts_leave(b);
		return 1;
	}
	printf("using %s\n", address);
	fflush(stdout);
	p[0] = (struct pollfd){ .fd = bts_fd(b), .events = POLLIN };
	p[1] = (struct pollfd){ .fd = stop_fd(), .events = POLLIN };
	while (time(NULL) < end && poll(p, 2, 500) >= 0 && !p[1].revents)
		if (p[0].revents && bts_dispatch(b) < 0)
			break;
	bts_unuse(u);
	printf("no longer using %s\n", address);
	bts_leave(b);
	return 0;
}

static int cmd_interval(const char *name, const char *adapter, const char *min, const char *max)
{
	struct bts *b = joined(name, adapter);
	struct pollfd p[2];

	if (!b)
		return 1;
	if (bts_le_interval(b, (unsigned)strtoul(min, NULL, 0), (unsigned)strtoul(max, NULL, 0)) < 0) {
		fprintf(stderr, "btshare: %s\n", bts_why());
		bts_leave(b);
		return 1;
	}
	printf("wanting %s to %s ms\n", min, max);
	fflush(stdout);
	p[0] = (struct pollfd){ .fd = bts_fd(b), .events = POLLIN };
	p[1] = (struct pollfd){ .fd = stop_fd(), .events = POLLIN };
	while (poll(p, 2, -1) >= 0 && !p[1].revents)
		if (p[0].revents && bts_dispatch(b) < 0)
			break;
	bts_leave(b);
	return 0;
}

static int cmd_forget(const char *name, const char *adapter, const char *address, int links)
{
	struct bts *b = joined(name, adapter);
	int r;

	if (!b)
		return 1;
	r = links ? bts_forget_links(b, address) : bts_forget(b, address);
	if (r < 0)
		fprintf(stderr, "btshare: %s\n", bts_why());
	bts_leave(b);
	return r < 0;
}

static int cmd_listen(const char *name, const char *adapter, const char *transport, const char *number, int encrypted)
{
	struct bts *b = joined(name, adapter);
	struct bts_spec spec = { .kind = BTS_LISTEN, .listen = { .transport = transport_of(transport),
				 .number = number ? (unsigned)strtoul(number, NULL, 0) : 0, .accepted = accepted,
				 .security = encrypted ? BTS_SEC_ENCRYPTED : BTS_SEC_NONE } };
	static const unsigned char serial_port[2] = { 0x11, 0x01 };
	struct bts_item *l;
	char buf[512], service[40];
	int i;

	if (!b)
		return 1;
	if (spec.listen.transport == BTS_RFCOMM) {	/* a service that can be found */
		snprintf(service, sizeof(service), "share-%.19s", name);
		spec.listen.service_uuid = serial_port;
		spec.listen.service_uuid_len = 2;
		spec.listen.service_name = service;
	}
	l = bts_add(b, &spec);
	if (!l) {
		fprintf(stderr, "btshare: %s\n", bts_why());
		bts_leave(b);
		return 1;
	}
	printf("listening on %s %s%#x\n", transport, spec.listen.transport == BTS_L2CAP ? "PSM " : "channel ", bts_number(l));
	fflush(stdout);
	if (spec.listen.transport == BTS_L2CAP)	/* so that a device can connect at all */
		share_advert(b, name);
	conns[0] = (struct pollfd){ .fd = bts_fd(b), .events = POLLIN };
	conns[1] = (struct pollfd){ .fd = stop_fd(), .events = POLLIN };
	while (poll(conns, (nfds_t)(2 + n_conns), -1) >= 0 && !conns[1].revents) {
		if (conns[0].revents && bts_dispatch(b) < 0)
			break;
		for (i = 2; i < 2 + n_conns; i++) {
			ssize_t n;

			if (!conns[i].revents)
				continue;
			n = read(conns[i].fd, buf, sizeof(buf));
			if ((n < 0 && (errno == EAGAIN || errno == EINTR)) || (n > 0 && write(conns[i].fd, buf, (size_t)n) == n))
				continue;
			printf("a connection has closed\n");
			fflush(stdout);
			bts_disconnect(b, conns[i].fd);
			conns[i--] = conns[2 + --n_conns];
		}
	}
	for (i = 2; i < 2 + n_conns; i++)
		bts_disconnect(b, conns[i].fd);
	bts_leave(b);
	printf("left\n");
	return 0;
}

static int connect_fd = -2;
static char connect_why[200];

static void connect_done(struct bts *b, int fd, void *user)
{
	(void)b;
	(void)user;
	connect_fd = fd;
	if (fd < 0)
		snprintf(connect_why, sizeof(connect_why), "%s", bts_why());
}

/* The whole of BUF to FD, which does not block: wait when it is full. */
static int write_all(int fd, const char *buf, size_t n)
{
	struct pollfd p = { .fd = fd, .events = POLLOUT };
	int tries = 0;

	while (n) {
		ssize_t w = write(fd, buf, n);

		if (w < 0 && errno == EAGAIN && tries++ < 50) {	/* a channel can be writable and still have no credit to send with */
			poll(&p, 1, 100);
			usleep(100000);
			continue;
		}
		if (w <= 0)
			return -1;
		buf += w;
		n -= (size_t)w;
	}
	return 0;
}

static int cmd_connect(int argc, char **argv)
{
	struct bts_target t = { .address = argv[4], .transport = transport_of(argv[5]), .number = (unsigned)strtoul(argv[6], NULL, 0) };
	struct pollfd p[3];
	struct bts *b;
	char buf[512];
	int fd, i, in_open = 1;

	for (i = 7; i < argc; i++) {
		if (!strcmp(argv[i], "encrypted"))
			t.security = BTS_SEC_ENCRYPTED;
		else if (!strcmp(argv[i], "pair"))
			t.pair = 1;
		else if (!strcmp(argv[i], "random"))
			t.random = 1;
		else
			return 2;
	}
	b = joined(argv[2], argv[3]);
	if (!b)
		return 1;
	t.done = connect_done;
	if (bts_connect(b, &t) < 0) {
		fprintf(stderr, "btshare: %s\n", bts_why());
		bts_leave(b);
		return 1;
	}
	p[0] = (struct pollfd){ .fd = bts_fd(b), .events = POLLIN };
	while (connect_fd == -2 && poll(p, 1, -1) >= 0)
		bts_dispatch(b);
	fd = connect_fd;
	if (fd < 0) {
		fprintf(stderr, "btshare: %s\n", connect_why);
		bts_leave(b);
		return 1;
	}
	printf("connected to %s\n", t.address);
	fflush(stdout);
	p[0] = (struct pollfd){ .fd = fd, .events = POLLIN };
	p[1] = (struct pollfd){ .fd = bts_fd(b), .events = POLLIN };
	p[2] = (struct pollfd){ .fd = STDIN_FILENO, .events = POLLIN };
	/* after the terminal's end, two seconds more for what the other side still sends */
	while (poll(p, in_open ? 3 : 2, in_open ? -1 : 2000) > 0) {
		ssize_t n;

		if (p[1].revents)
			bts_dispatch(b);
		if (p[0].revents) {
			n = read(fd, buf, sizeof(buf));
			if (n <= 0) {
				printf("the channel has closed\n");
				break;
			}
			if (write(STDOUT_FILENO, buf, (size_t)n) < 0)
				break;
		}
		if (in_open && p[2].revents) {
			n = read(STDIN_FILENO, buf, sizeof(buf));
			if (n <= 0)
				in_open = 0;
			else if (write_all(fd, buf, (size_t)n) < 0) {
				fprintf(stderr, "btshare: writing to the channel: %s\n", strerror(errno));
				break;
			}
		}
	}
	bts_disconnect(b, fd);
	bts_leave(b);
	return 0;
}

int main(int argc, char **argv)
{
	if (argc >= 5 && argc <= 7 && !strcmp(argv[1], "listen") && (transport_of(argv[4]) == BTS_L2CAP || transport_of(argv[4]) == BTS_RFCOMM)) {
		int enc = !strcmp(argv[argc - 1], "encrypted");

		return cmd_listen(argv[2], argv[3], argv[4], argc - enc == 6 ? argv[5] : NULL, enc);
	}
	if (argc >= 5 && !strcmp(argv[1], "gattc")) {
		int r = cmd_gattc(argc, argv);

		if (r != 2)
			return r;
		goto usage;
	}
	if (argc >= 5 && argc <= 7 && !strcmp(argv[1], "gatt")) {
		int i, each = 0, enc = 0;

		for (i = 5; i < argc; i++) {
			if (!strcmp(argv[i], "each"))
				each = 1;
			else if (!strcmp(argv[i], "encrypted"))
				enc = 1;
			else
				goto usage;
		}
		return cmd_gatt(argv[2], argv[3], argv[4], each, enc);
	}
	if (argc >= 4 && argc <= 7 && !strcmp(argv[1], "pairing")) {
		int i, disc = 0, once = 0;
		const char *seconds = NULL;

		for (i = 4; i < argc; i++) {
			if (!strcmp(argv[i], "discoverable"))
				disc = 1;
			else if (!strcmp(argv[i], "once"))
				once = 1;
			else if (i == 4)
				seconds = argv[i];
			else
				goto usage;
		}
		return cmd_pairing(argv[2], argv[3], seconds, disc, once);
	}
	if ((argc == 5 || (argc == 6 && !strcmp(argv[5], "links"))) && !strcmp(argv[1], "forget"))
		return cmd_forget(argv[2], argv[3], argv[4], argc == 6);
	if (argc == 5 && !strcmp(argv[1], "keys"))
		return cmd_keys(argv[2], argv[3], argv[4]);
	if (argc == 7 && !strcmp(argv[1], "use") && (!strcmp(argv[5], "classic") || !strcmp(argv[5], "le")))
		return cmd_use(argv[2], argv[3], argv[4], argv[5][0] == 'c', argv[6]);
	if (argc == 6 && !strcmp(argv[1], "interval"))
		return cmd_interval(argv[2], argv[3], argv[4], argv[5]);
	if (argc >= 7 && !strcmp(argv[1], "connect") && transport_of(argv[5])) {
		int r = cmd_connect(argc, argv);

		if (r != 2)
			return r;
		goto usage;
	}
	if (argc >= 3 && argc <= 4 && !strcmp(argv[1], "join"))
		return join(argv[2], argc == 4 ? argv[3] : NULL, NULL, 0, 0, NULL);
	if (argc >= 5 && argc <= 6 && !strcmp(argv[1], "advertise") && (argc == 5 || !strcmp(argv[5], "connectable")))
		return join(argv[2], argv[3], argv[4], argc == 6, 0, NULL);
	if (argc >= 4 && argc <= 6 && !strcmp(argv[1], "scan")) {
		int active = argc > 4 && !strcmp(argv[4], "active");

		if (argc == 6 && !active)
			goto usage;
		return join(argv[2], argv[3], NULL, 0, 1 + active, argc == 6 ? argv[5] : argc == 5 && !active ? argv[4] : NULL);
	}
	if (argc == 2 && !strcmp(argv[1], "status"))
		return status();
usage:
	fprintf(stderr, "usage: btshare join NAME [hciN | ADDRESS]\n"
			"       btshare scan NAME hciN|ADDRESS [active] [UUID128]\n"
			"       btshare listen NAME hciN|ADDRESS l2cap|rfcomm [NUMBER] [encrypted]\n"
			"       btshare connect NAME hciN|ADDRESS DEVICE l2cap|rfcomm|gatt NUMBER [encrypted] [pair] [random]\n"
			"       btshare gatt NAME hciN|ADDRESS UUID16 [each] [encrypted]\n"
			"       btshare gattc NAME hciN|ADDRESS DEVICE [encrypted] [pair] [random] [long]\n"
			"       btshare pairing NAME hciN|ADDRESS [SECONDS] [discoverable] [once]\n"
			"       btshare forget NAME hciN|ADDRESS DEVICE [links]\n"
			"       btshare keys NAME hciN|ADDRESS DEVICE\n"
			"       btshare use NAME hciN|ADDRESS DEVICE classic|le SECONDS\n"
			"       btshare interval NAME hciN|ADDRESS MIN MAX\n"
			"       btshare advertise NAME hciN|ADDRESS LOCALNAME [connectable]\n"
			"       btshare status\n");
	return 2;
}
