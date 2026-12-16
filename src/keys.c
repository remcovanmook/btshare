// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * The keys of pairings, from their files into the kernel.
 *
 * The kernel has no command that adds one key: a program loads a whole list, and that list
 * replaces what the kernel had. So every program loads every key, from the same files, and takes
 * the same lock while it does: a load that ran while another program stored a new key would
 * otherwise take that key out of the kernel again.
 *
 * The files are bluetoothd's, in its format: <dir>/<adapter>/<device>/info, a key file with
 * [LinkKey], [LongTermKey], [PeripheralLongTermKey] (older: [SlaveLongTermKey]) and
 * [IdentityResolvingKey]. Two directories are read: btshare's own, and bluetoothd's
 * (/var/lib/bluetooth), which is never written. A device in both has its keys from the first.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <endian.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <unistd.h>

#include "internal.h"

#define BLUEZ_KEYS	"/var/lib/bluetooth"
#define MAX_DEVICES	1000	/* far below what one management command holds (65535 bytes) */

/* The kernel's key records (include/net/bluetooth/mgmt.h); addr: 6 bytes and the address type. */
struct link_key { uint8_t addr[7], type, val[16], pin_len; } __attribute__((packed));
struct ltk { uint8_t addr[7], type, central, enc_size; uint16_t ediv; uint64_t rand; uint8_t val[16]; } __attribute__((packed));
struct irk { uint8_t addr[7], val[16]; } __attribute__((packed));

struct keys {
	struct link_key *lk;
	struct ltk *ltk;
	struct irk *irk;
	int n_lk, n_ltk, n_irk, n_dev;
};

/* The value of KEY in [GROUP] of a key file's TEXT (it ends at the line's end), or NULL. */
static const char *info_get(const char *text, const char *group, const char *key)
{
	size_t gl = strlen(group), kl = strlen(key);
	const char *p = text;
	int in = 0;

	while (*p) {
		if (*p == '[')
			in = !strncmp(p + 1, group, gl) && p[1 + gl] == ']';
		else if (in && !strncmp(p, key, kl) && p[kl] == '=')
			return p + kl + 1;
		while (*p && *p != '\n')
			p++;
		if (*p)
			p++;
	}
	return NULL;
}

static uint64_t info_num(const char *text, const char *group, const char *key, uint64_t otherwise)
{
	const char *v = info_get(text, group, key);
	uint64_t n = 0;

	if (!v || *v < '0' || *v > '9')
		return otherwise;
	for (; *v >= '0' && *v <= '9'; v++)
		n = n * 10 + (uint64_t)(*v - '0');
	return n;
}

/* [GROUP] Key: 32 hex digits. 0, or -1. */
static int info_key(const char *text, const char *group, uint8_t val[16])
{
	const char *v = info_get(text, group, "Key");
	int i;

	if (!v)
		return -1;
	for (i = 0; i < 16; i++) {
		if (bts_hex(v[2 * i]) < 0 || bts_hex(v[2 * i + 1]) < 0)
			return -1;
		val[i] = (uint8_t)(bts_hex(v[2 * i]) << 4 | bts_hex(v[2 * i + 1]));
	}
	return 0;
}

static int known(const struct keys *k, const uint8_t addr[6])
{
	int i;

	for (i = 0; i < k->n_lk; i++)
		if (!memcmp(k->lk[i].addr, addr, 6))
			return 1;
	for (i = 0; i < k->n_ltk; i++)
		if (!memcmp(k->ltk[i].addr, addr, 6))
			return 1;
	for (i = 0; i < k->n_irk; i++)
		if (!memcmp(k->irk[i].addr, addr, 6))
			return 1;
	return 0;
}

/* One device's keys, as bluetoothd's load_devices() takes them from its file. */
static void load_device(struct keys *k, const char *dir, const char *peer)
{
	static const char *const groups[] = { "LongTermKey", "PeripheralLongTermKey", "SlaveLongTermKey" };
	char text[4096], path[PATH_LEN];
	uint8_t addr[7], val[16];
	const char *v;
	ssize_t n;
	int fd, i, before = k->n_lk + k->n_ltk + k->n_irk;

	if (bts_addr_parse(peer, addr) < 0 || known(k, addr) || k->n_dev >= MAX_DEVICES ||
	    snprintf(path, sizeof(path), "%s/%s/info", dir, peer) >= (int)sizeof(path))
		return;
	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return;
	n = read(fd, text, sizeof(text) - 1);
	close(fd);
	if (n <= 0)
		return;
	text[n] = 0;
	v = info_get(text, "General", "AddressType");
	addr[6] = v && !strncmp(v, "static", 6) ? BDADDR_LE_RANDOM : BDADDR_LE_PUBLIC;

	if (info_key(text, "LinkKey", val) == 0) {
		struct link_key *e = &k->lk[k->n_lk++];

		memset(e, 0, sizeof(*e));
		memcpy(e->addr, addr, 6);
		e->addr[6] = BDADDR_BREDR;
		memcpy(e->val, val, 16);
		e->type = (uint8_t)info_num(text, "LinkKey", "Type", 0);
		e->pin_len = (uint8_t)info_num(text, "LinkKey", "PINLength", 0);
	}
	for (i = 0; i < 3; i++) {
		struct ltk *e = &k->ltk[k->n_ltk];

		/* SlaveLongTermKey: the older name of the one before it */
		if ((i == 2 && info_get(text, groups[1], "Key")) || info_key(text, groups[i], val) < 0)
			continue;
		memset(e, 0, sizeof(*e));
		memcpy(e->addr, addr, 7);
		memcpy(e->val, val, 16);
		e->central = i == 0;
		e->type = (uint8_t)info_num(text, groups[i], "Authenticated", 0);
		e->enc_size = (uint8_t)info_num(text, groups[i], "EncSize", 16);
		e->ediv = htole16((uint16_t)info_num(text, groups[i], "EDiv", 0));
		e->rand = htole64(info_num(text, groups[i], "Rand", 0));
		k->n_ltk++;
	}
	if (info_key(text, "IdentityResolvingKey", val) == 0) {
		struct irk *e = &k->irk[k->n_irk++];

		memcpy(e->addr, addr, 7);
		memcpy(e->val, val, 16);
	}
	if (k->n_lk + k->n_ltk + k->n_irk > before)
		k->n_dev++;
}

/* Every device in <STORE>/<adapter>. */
static void load_store(struct keys *k, const char *store, const char *adapter)
{
	char dir[PATH_LEN];
	struct dirent *e;
	DIR *d;

	if (snprintf(dir, sizeof(dir), "%s/%s", store, adapter) >= (int)sizeof(dir))
		return;
	d = opendir(dir);
	if (!d)
		return;
	while ((e = readdir(d)))
		if (strlen(e->d_name) == 17)
			load_device(k, dir, e->d_name);
	closedir(d);
}

/* For the tests: the keys of the adapter in the two directories, counted. */
int bts_keys_count(const char *key_dir, const char *bluez_dir, const char *adapter, int counts[4])
{
	struct keys k = { 0 };

	k.lk = calloc(MAX_DEVICES, sizeof(*k.lk));
	k.ltk = calloc(2 * MAX_DEVICES, sizeof(*k.ltk));
	k.irk = calloc(MAX_DEVICES, sizeof(*k.irk));
	if (!k.lk || !k.ltk || !k.irk) {
		free(k.lk); free(k.ltk); free(k.irk);
		return -1;
	}
	load_store(&k, key_dir, adapter);
	if (bluez_dir && strcmp(key_dir, bluez_dir))
		load_store(&k, bluez_dir, adapter);
	counts[0] = k.n_dev; counts[1] = k.n_lk; counts[2] = k.n_ltk; counts[3] = k.n_irk;
	free(k.lk); free(k.ltk); free(k.irk);
	return 0;
}

static int send_list(struct bts *b, unsigned op, size_t head, int n, const void *list, size_t each)
{
	size_t len = head + (size_t)n * each;
	uint8_t *buf = calloc(1, len);
	int st;

	if (!buf)
		return -1;
	buf[head - 2] = (uint8_t)n;	/* the count: the last two bytes before the list */
	buf[head - 1] = (uint8_t)(n >> 8);
	if (n)
		memcpy(buf + head, list, (size_t)n * each);
	st = bts_mgmt_cmd(b, (unsigned)b->index, op, buf, len, NULL, 0, NULL);
	free(buf);
	return st;
}

/* Load every key into the kernel, under the lock. 0, or -1 with bts_why(). */
int bts_keys_load(struct bts *b)
{
	struct keys k = { 0 };
	char lock[PATH_LEN];
	int fd, st = -1;

	snprintf(lock, sizeof(lock), "%s/keys.lock", b->run);
	fd = open(lock, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
	if (fd < 0 || flock(fd, LOCK_EX) < 0) {
		bts_fail(errno == EACCES ? EPERM : errno, "%s: %s", lock, strerror(errno));
		if (fd >= 0)
			close(fd);
		return -1;
	}
	k.lk = calloc(MAX_DEVICES, sizeof(*k.lk));
	k.ltk = calloc(2 * MAX_DEVICES, sizeof(*k.ltk));
	k.irk = calloc(MAX_DEVICES, sizeof(*k.irk));
	if (k.lk && k.ltk && k.irk) {
		load_store(&k, b->key_dir, b->addr_s);
		if (strcmp(b->key_dir, BLUEZ_KEYS))
			load_store(&k, BLUEZ_KEYS, b->addr_s);
		/*
		 * Link keys have a "debug keys" byte before the count. An adapter without classic
		 * Bluetooth, or without LE, refuses the list it has no use for (not supported, invalid
		 * parameters): that is no failure.
		 */
		int lists[3] = {
			send_list(b, OP_LOAD_LINK_KEYS, 3, k.n_lk, k.lk, sizeof(*k.lk)),
			send_list(b, OP_LOAD_LTKS, 2, k.n_ltk, k.ltk, sizeof(*k.ltk)),
			send_list(b, OP_LOAD_IRKS, 2, k.n_irk, k.irk, sizeof(*k.irk)),
		};
		int i;

		for (st = 0, i = 0; i < 3; i++)
			if (lists[i] && lists[i] != 0x0c && lists[i] != 0x0d)
				st = lists[i];
		b->n_keys = k.n_dev;
	}
	free(k.lk); free(k.ltk); free(k.irk);
	close(fd);	/* and with it the lock */
	if (st)
		bts_fail(st == ST_PERMISSION_DENIED ? EPERM : EIO, st == ST_PERMISSION_DENIED ?
			 "loading keys needs root (CAP_NET_ADMIN)" : "the kernel did not take the keys");
	return st ? -1 : 0;
}
