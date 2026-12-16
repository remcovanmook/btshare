// SPDX-License-Identifier: BSD-2-Clause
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
#include <sys/stat.h>
#include <unistd.h>

#include "internal.h"

#define BLUEZ_KEYS	"/var/lib/bluetooth"
#define MAX_DEVICES	1000	/* far below what one management command holds (65535 bytes) */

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

static int lock_keys(const char *run);

/* Load every key into the kernel, under the lock. 0, or -1 with bts_why(). */
int bts_keys_load(struct bts *b)
{
	struct keys k = { 0 };
	char lock[PATH_LEN];
	int fd, st = -1;

	snprintf(lock, sizeof(lock), "%s/keys.lock", b->run);
	fd = lock_keys(b->run);
	if (fd < 0) {
		bts_fail(errno == EACCES ? EPERM : errno, "%s: %s", lock, strerror(errno));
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

/* ---- storing ---- */

static int lock_keys(const char *run)
{
	char lock[PATH_LEN];
	int fd;

	snprintf(lock, sizeof(lock), "%s/keys.lock", run);
	fd = open(lock, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
	if (fd >= 0 && flock(fd, LOCK_EX) < 0) {
		close(fd);
		fd = -1;
	}
	return fd;
}

static char *put_key(char *p, const uint8_t val[16])
{
	int i;

	for (i = 0; i < 16; i++)
		p += sprintf(p, "%02X", val[i]);
	return p;
}

/*
 * The keys of a pairing, as a new info file for the device: what was there is replaced. The
 * device's directory is named by its identity address: the one its long-term key is for.
 */
int bts_keys_store(const char *run, const char *key_dir, const char *adapter, const struct bts_newkeys *k)
{
	char text[1024], path[PATH_LEN], peer[18], *p = text;
	const uint8_t *id = k->n_ltk ? k->ltk[0].addr : k->has_lk ? k->lk.addr : k->peer;
	int type = k->n_ltk ? k->ltk[0].addr[6] : k->peer[6];
	int fd, lock, i, r = -1;

	if (k->n_ltk > 2 || (!k->n_ltk && !k->has_lk)) {
		bts_fail(EINVAL, "no keys to store");
		return -1;
	}
	bts_addr_str(peer, id);
	p += sprintf(p, "[General]\nAddressType=%s\n", type == BDADDR_LE_RANDOM ? "static" : "public");
	if (k->has_lk) {
		p = put_key(p + sprintf(p, "\n[LinkKey]\nKey="), k->lk.val);
		p += sprintf(p, "\nType=%u\nPINLength=%u\n", k->lk.type, k->lk.pin_len);
	}
	for (i = 0; i < k->n_ltk; i++) {
		const struct ltk *l = &k->ltk[i];
		const char *groups[2] = { l->central ? "LongTermKey" : "PeripheralLongTermKey", l->central ? NULL : "SlaveLongTermKey" };
		int g;

		for (g = 0; g < 2 && groups[g]; g++) {
			p = put_key(p + sprintf(p, "\n[%s]\nKey=", groups[g]), l->val);
			p += sprintf(p, "\nAuthenticated=%u\nEncSize=%u\nEDiv=%u\nRand=%llu\n", l->type, l->enc_size,
				     le16toh(l->ediv), (unsigned long long)le64toh(l->rand));
		}
	}
	if (k->has_irk) {
		p = put_key(p + sprintf(p, "\n[IdentityResolvingKey]\nKey="), k->irk.val);
		*p++ = '\n';
	}
	lock = lock_keys(run);
	if (lock < 0) {
		bts_fail(errno, "the key lock: %s", strerror(errno));
		return -1;
	}
	mkdir(key_dir, 0700);
	snprintf(path, sizeof(path), "%s/%s", key_dir, adapter);
	mkdir(path, 0700);
	snprintf(path, sizeof(path), "%s/%s/%s", key_dir, adapter, peer);
	mkdir(path, 0700);
	snprintf(path, sizeof(path), "%s/%s/%s/info", key_dir, adapter, peer);
	fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
	if (fd < 0)
		bts_fail(errno, "%s: %s", path, strerror(errno));
	else {
		r = write(fd, text, (size_t)(p - text)) == p - text ? 0 : -1;
		if (r < 0)
			bts_fail(errno, "%s: %s", path, strerror(errno));
		close(fd);
	}
	close(lock);
	return r;
}

/* Remove a device's key file. 0 also when there was none. */
int bts_keys_forget(const char *run, const char *key_dir, const char *adapter, const char *device)
{
	char path[PATH_LEN];
	int lock = lock_keys(run), r;

	if (lock < 0) {
		bts_fail(errno, "the key lock: %s", strerror(errno));
		return -1;
	}
	snprintf(path, sizeof(path), "%s/%s/%s/info", key_dir, adapter, device);
	r = unlink(path) < 0 && errno != ENOENT ? -1 : 0;
	if (r < 0)
		bts_fail(errno, "%s: %s", path, strerror(errno));
	snprintf(path, sizeof(path), "%s/%s/%s", key_dir, adapter, device);
	rmdir(path);
	close(lock);
	return r;
}
