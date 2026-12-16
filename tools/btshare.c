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
 *   btshare status                who has joined which adapter, and what they have claimed
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/signalfd.h>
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
		FILE *f;

		if (e->d_name[0] == '.')
			continue;
		snprintf(path, sizeof(path), "%s/%s", dir, e->d_name);
		owner[0] = 0;
		f = fopen(path, "r");
		if (f) {
			if (fgets(owner, sizeof(owner), f))
				owner[strcspn(owner, "\n")] = 0;
			fclose(f);
		}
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
		list(run, e->d_name, "sdp", "sdp");
		list(run, e->d_name, "gatt", "gatt");
	}
	closedir(d);
	return 0;
}

int main(int argc, char **argv)
{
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
			"       btshare advertise NAME hciN|ADDRESS LOCALNAME [connectable]\n"
			"       btshare status\n");
	return 2;
}
