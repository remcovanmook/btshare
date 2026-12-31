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
 *
 * A key can also be given to a device for as long as a program runs (bts_set_keys). It is in no
 * file of those two, but every program has to load it, or its own load would take it out of the
 * kernel. So it is in a third directory, which goes before them: "keys", beside the adapter's
 * lock, root's alone. Each device there is a claim (claim.c) that holds the same text as an info
 * file, so the key of a program that has gone is not loaded again.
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

const char *bts_bluez_keys = "/var/lib/bluetooth";	/* the tests put it elsewhere */
#define BLUEZ_KEYS	bts_bluez_keys
#define MAX_DEVICES	1000
#define CMD_MAX		1028	/* a management command, as the kernel takes it by default */
#define BT_SNDMTU	12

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

/*
 * A device's file, whole, as a string: its length, or -1. bluetoothd's files have more than keys
 * in them, and the keys may come last: a file that does not fit is not read in part.
 */
#define INFO_MAX	16384
static ssize_t read_info(const char *path, char text[INFO_MAX])
{
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	ssize_t n, got = 0;

	if (fd < 0)
		return -1;
	while ((n = read(fd, text + got, (size_t)(INFO_MAX - got))) > 0)
		got += n;
	close(fd);
	if (n < 0 || got == INFO_MAX) {
		errno = n < 0 ? errno : EFBIG;
		return -1;
	}
	text[got] = 0;
	return got;
}

/* Write LEN bytes of TEXT as the file PATH: all of it or, when anything fails, the file as it was. */
static int write_info(const char *path, const char *text, size_t len)
{
	char tmp[PATH_LEN + 8];
	int fd, e;

	snprintf(tmp, sizeof(tmp), "%s.new", path);
	fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0600);
	if (fd < 0)
		return -1;
	if (write(fd, text, len) != (ssize_t)len || fsync(fd) < 0 || rename(tmp, path) < 0) {
		e = errno;
		close(fd);
		unlink(tmp);
		errno = e;
		return -1;
	}
	close(fd);
	return 0;
}

/* The keys in PATH, which is DEVICE's info file, as bluetoothd's load_devices() takes them from it. */
static void load_file(struct keys *k, const char *path, const char *peer)
{
	static const char *const groups[] = { "LongTermKey", "PeripheralLongTermKey", "SlaveLongTermKey" };
	char text[INFO_MAX];
	uint8_t addr[7], val[16];
	const char *v;
	int i, before = k->n_lk + k->n_ltk + k->n_irk;

	if (bts_addr_parse(peer, addr) < 0 || known(k, addr) || k->n_dev >= MAX_DEVICES)
		return;
	if (read_info(path, text) <= 0)
		return;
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

/* Something of the adapter whose directory is RUN, beside that directory: ".<adapter>.<what>". */
static void beside(char path[PATH_LEN], const char *run, const char *what)
{
	const char *base = strrchr(run, '/');

	if (base)
		snprintf(path, PATH_LEN, "%.*s/.%s.%s", (int)(base - run), run, base + 1, what);
	else
		snprintf(path, PATH_LEN, ".%s.%s", run, what);
}

/*
 * What keys DEVICE has, for classic Bluetooth and for LE: BTS_KEY_* bits, the key's size in the
 * next byte; LE's the same, 16 bits up. A device in more than one directory has its keys from the
 * first, as when they are loaded: what running programs gave it, then the two of files.
 */
unsigned bts_keys_of(const char *run, const char *key_dir, const char *adapter, const char *device)
{
	static const char *const groups[] = { "PeripheralLongTermKey", "SlaveLongTermKey", "LongTermKey" };
	const char *stores[2] = { key_dir, strcmp(key_dir, BLUEZ_KEYS) ? BLUEZ_KEYS : NULL };
	char text[INFO_MAX], path[PATH_LEN], dir[PATH_LEN];
	uint8_t val[16];
	unsigned out = 0, t;
	int s, i;

	for (s = -1; s < 2 && !out; s++) {
		if (s < 0) {
			beside(dir, run, "keys");
			if (snprintf(path, sizeof(path), "%s/%s", dir, device) >= (int)sizeof(path) || !bts_claim_alive(path))
				continue;
		} else if (!stores[s] || snprintf(path, sizeof(path), "%s/%s/%s/info", stores[s], adapter, device) >= (int)sizeof(path))
			continue;
		if (read_info(path, text) <= 0)
			continue;
		if (info_key(text, "LinkKey", val) == 0) {
			t = (unsigned)info_num(text, "LinkKey", "Type", 0);
			out |= BTS_KEY_PRESENT | (t == 5 || t == 8 ? BTS_KEY_AUTH : 0) | (t == 7 || t == 8 ? BTS_KEY_SC : 0) | 16u << 8;
		}
		for (i = 0; i < 3; i++)
			if (info_key(text, groups[i], val) == 0) {
				t = (unsigned)info_num(text, groups[i], "Authenticated", 0);
				out |= (BTS_KEY_PRESENT | (t == 1 || t == 3 ? BTS_KEY_AUTH : 0) | (t == 2 || t == 3 ? BTS_KEY_SC : 0) |
					((unsigned)info_num(text, groups[i], "EncSize", 16) & 0xff) << 8) << 16;
				break;
			}
	}
	return out;
}

/* Every device in <STORE>/<adapter>. */
static void load_store(struct keys *k, const char *store, const char *adapter)
{
	char dir[PATH_LEN], path[PATH_LEN];
	struct dirent *e;
	DIR *d;

	if (snprintf(dir, sizeof(dir), "%s/%s", store, adapter) >= (int)sizeof(dir))
		return;
	d = opendir(dir);
	if (!d)
		return;
	while ((e = readdir(d)))
		if (strlen(e->d_name) == 17 && snprintf(path, sizeof(path), "%s/%s/info", dir, e->d_name) < (int)sizeof(path))
			load_file(k, path, e->d_name);
	closedir(d);
}

/* Every device that a running program has given a key. Of one that has gone the claim is removed: the caller has the lock. */
static void load_given(struct keys *k, const char *run)
{
	char dir[PATH_LEN], path[PATH_LEN];
	struct dirent *e;
	int dead;
	DIR *d;

	beside(dir, run, "keys");
	d = opendir(dir);
	if (!d)
		return;
	while ((e = readdir(d))) {
		if (strlen(e->d_name) != 17 || snprintf(path, sizeof(path), "%s/%s", dir, e->d_name) >= (int)sizeof(path))
			continue;
		dead = bts_claim_dead(path);
		if (dead >= 0)
			bts_claim_bury(path, dead);
		else if (errno == EBUSY)
			load_file(k, path, e->d_name);
	}
	closedir(d);
}

/* For the tests: the keys of the adapter in the directories, counted. RUN: or NULL. */
int bts_keys_count(const char *run, const char *key_dir, const char *bluez_dir, const char *adapter, int counts[4])
{
	struct keys k = { 0 };

	k.lk = calloc(MAX_DEVICES, sizeof(*k.lk));
	k.ltk = calloc(2 * MAX_DEVICES, sizeof(*k.ltk));
	k.irk = calloc(MAX_DEVICES, sizeof(*k.irk));
	if (!k.lk || !k.ltk || !k.irk) {
		free(k.lk); free(k.ltk); free(k.irk);
		return -1;
	}
	if (run)
		load_given(&k, run);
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

static int load_locked(struct bts *b);

/* Load every key into the kernel, under the lock. 0, or -1 with bts_why(). */
int bts_keys_load(struct bts *b)
{
	char lock[PATH_LEN];
	int fd, r;

	beside(lock, b->run, "keys.lock");
	fd = lock_keys(b->run);
	if (fd < 0) {
		bts_fail(errno == EACCES ? EPERM : errno, "%s: %s", lock, strerror(errno));
		return -1;
	}
	r = load_locked(b);
	close(fd);	/* and with it the lock */
	return r;
}

static int load_locked(struct bts *b)
{
	struct keys k = { 0 };
	int st = -1;

	k.lk = calloc(MAX_DEVICES, sizeof(*k.lk));
	k.ltk = calloc(2 * MAX_DEVICES, sizeof(*k.ltk));
	k.irk = calloc(MAX_DEVICES, sizeof(*k.irk));
	if (k.lk && k.ltk && k.irk) {
		load_given(&k, b->run);
		load_store(&k, b->key_dir, b->addr_s);
		if (strcmp(b->key_dir, BLUEZ_KEYS))
			load_store(&k, BLUEZ_KEYS, b->addr_s);
		/*
		 * Link keys have a "debug keys" byte before the count. An adapter without classic
		 * Bluetooth, or without LE, refuses the list it has no use for (not supported, invalid
		 * parameters): that is no failure.
		 */
		/*
		 * A command is 1028 bytes at most, unless the kernel lets the socket's limit be raised.
		 * A list that does not fit would be refused whole, and a list replaces what the kernel
		 * had: so what fits is loaded, what running programs gave first, then the key
		 * directory's own devices.
		 */
		size_t need = 16 + (size_t)k.n_ltk * sizeof(*k.ltk);
		uint16_t mtu;

		if (need < 16 + (size_t)k.n_lk * sizeof(*k.lk))
			need = 16 + (size_t)k.n_lk * sizeof(*k.lk);
		if (need < 16 + (size_t)k.n_irk * sizeof(*k.irk))
			need = 16 + (size_t)k.n_irk * sizeof(*k.irk);
		mtu = need > 65000 ? 65000 : (uint16_t)need;
		if (need > CMD_MAX && (need > 65000 || setsockopt(b->mgmt, SOL_BLUETOOTH, BT_SNDMTU, &mtu, sizeof(mtu)) < 0)) {
			size_t room = (need > 65000 ? 65000 : CMD_MAX) - 6;

			if ((size_t)k.n_lk > (room - 3) / sizeof(*k.lk))
				k.n_lk = (int)((room - 3) / sizeof(*k.lk));
			if ((size_t)k.n_ltk > (room - 2) / sizeof(*k.ltk))
				k.n_ltk = (int)((room - 2) / sizeof(*k.ltk));
			if ((size_t)k.n_irk > (room - 2) / sizeof(*k.irk))
				k.n_irk = (int)((room - 2) / sizeof(*k.irk));
		}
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
	if (st)
		bts_fail(st == ST_PERMISSION_DENIED ? EPERM : EIO, st == ST_PERMISSION_DENIED ?
			 "loading keys needs root (CAP_NET_ADMIN)" : "the kernel did not take the keys");
	return st ? -1 : 0;
}

/* ---- storing ---- */

/*
 * The lock's file, for the adapter whose directory is RUN: beside that directory, not in it. The
 * group writes in an adapter's directory, and a member could put a file of its own in the lock's
 * place and keep it locked. The directory above is root's, and only root takes this lock.
 */
static int lock_keys(const char *run)
{
	char lock[PATH_LEN];
	int fd;

	beside(lock, run, "keys.lock");
	fd = open(lock, O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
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

/* Copy [GROUP] of a key file's TEXT, as it is, to P (which ends at END). The new P. */
static char *carry(char *p, const char *end, const char *text, const char *group)
{
	size_t gl = strlen(group);
	const char *q = text, *e;
	int in = 0;

	while (*q) {
		for (e = q; *e && *e != '\n'; e++)
			;
		if (*q == '[')
			in = !strncmp(q + 1, group, gl) && q[1 + gl] == ']';
		if (in && e > q && p + (e - q) + 3 < end) {
			if (*q == '[')
				*p++ = '\n';
			memcpy(p, q, (size_t)(e - q));
			p += e - q;
			*p++ = '\n';
		}
		q = *e ? e + 1 : e;
	}
	return p;
}

/* The keys of K as the text of an info file, its device's address type first, into P. The end of it. */
#define TEXT_MAX	2048	/* and room for what is carried over */
static char *keys_text(char *p, const struct bts_newkeys *k)
{
	int type = k->n_ltk ? k->ltk[0].addr[6] : k->peer[6], i, g;

	p += sprintf(p, "[General]\nAddressType=%s\n", type == BDADDR_LE_RANDOM ? "static" : "public");
	if (k->has_lk) {
		p = put_key(p + sprintf(p, "\n[LinkKey]\nKey="), k->lk.val);
		p += sprintf(p, "\nType=%u\nPINLength=%u\n", k->lk.type, k->lk.pin_len);
	}
	for (i = 0; i < k->n_ltk; i++) {
		const struct ltk *l = &k->ltk[i];
		const char *groups[2] = { l->central ? "LongTermKey" : "PeripheralLongTermKey", l->central ? NULL : "SlaveLongTermKey" };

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
	return p;
}

/* Put TEXT in place as PEER's info file in the key directory. 0, or -1 with bts_why(). */
static int place(const char *key_dir, const char *adapter, const char *peer, const char *text, size_t len)
{
	char path[PATH_LEN];
	int r;

	mkdir(key_dir, 0700);
	snprintf(path, sizeof(path), "%s/%s", key_dir, adapter);
	mkdir(path, 0700);
	snprintf(path, sizeof(path), "%s/%s/%s", key_dir, adapter, peer);
	mkdir(path, 0700);
	snprintf(path, sizeof(path), "%s/%s/%s/info", key_dir, adapter, peer);
	/* in one step: a machine that loses power here keeps the keys the device had */
	r = write_info(path, text, len);
	if (r < 0)
		bts_fail(errno, "%s: %s", path, strerror(errno));
	return r;
}

/*
 * The keys of a pairing, as a new info file for the device. What the device had for the other
 * kind of link is kept; the rest of what was there is replaced. The
 * device's directory is named by its identity address: the one its long-term key is for.
 */
int bts_keys_store(const char *run, const char *key_dir, const char *adapter, const struct bts_newkeys *k)
{
	char text[TEXT_MAX], path[PATH_LEN], peer[18], *p;
	const uint8_t *id = k->n_ltk ? k->ltk[0].addr : k->has_lk ? k->lk.addr : k->peer;
	int lock, i, r;

	if (k->n_ltk > 2 || (!k->n_ltk && !k->has_lk)) {
		bts_fail(EINVAL, "no keys to store");
		return -1;
	}
	bts_addr_str(peer, id);
	p = keys_text(text, k);
	lock = lock_keys(run);
	if (lock < 0) {
		bts_fail(errno, "the key lock: %s", strerror(errno));
		return -1;
	}
	/*
	 * A pairing is over one kind of link, and the file has both kinds' keys: what the device has
	 * for the other kind stays. Its file may be bluetoothd's, which ours will stand before.
	 */
	{
		static const char *const le[] = { "LongTermKey", "PeripheralLongTermKey", "SlaveLongTermKey", "IdentityResolvingKey" };
		const char *stores[2] = { key_dir, strcmp(key_dir, BLUEZ_KEYS) ? BLUEZ_KEYS : NULL };
		char old[INFO_MAX];
		ssize_t n = 0;
		int s;

		for (s = 0; s < 2 && n <= 0; s++) {
			if (!stores[s])
				continue;
			snprintf(path, sizeof(path), "%s/%s/%s/info", stores[s], adapter, peer);
			n = read_info(path, old);
		}
		if (n <= 0)
			old[0] = 0;
		if (!k->has_lk)
			p = carry(p, text + sizeof(text), old, "LinkKey");
		for (i = 0; !k->n_ltk && i < 4; i++)
			p = carry(p, text + sizeof(text), old, le[i]);
	}
	r = place(key_dir, adapter, peer, text, (size_t)(p - text));
	close(lock);
	return r;
}

/* ---- keys that a program gives a device ---- */

struct bts_given {
	struct bts_given *next;
	int claim;
	char device[18];
};

/* The directory of the keys that are in no file, which only root may look in. 0, or -1 with bts_why(). */
static int given_dir(char dir[PATH_LEN], const char *run)
{
	struct stat st;
	int fd, ok, e;

	beside(dir, run, "keys");
	mkdir(dir, 0700);
	fd = open(dir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
	ok = fd >= 0 && fstat(fd, &st) == 0 && fchmod(fd, 0700) == 0;
	e = errno;
	if (fd >= 0)
		close(fd);
	if (ok && st.st_uid != geteuid()) {
		ok = 0;
		e = EPERM;
	}
	if (!ok)
		bts_fail(e, "%s: %s", dir, strerror(e));
	return ok ? 0 : -1;
}

/* Take back what this program gave DEVICE, the caller having the lock: 1, or 0 when it gave nothing. */
static int take_back(struct bts *b, const char *device)
{
	struct bts_given **at, *g;
	char dir[PATH_LEN], path[PATH_LEN];
	struct stat ours, there;

	for (at = &b->given; *at && strcmp((*at)->device, device); at = &(*at)->next)
		;
	g = *at;
	if (!g)
		return 0;
	*at = g->next;
	beside(dir, b->run, "keys");
	/* bts_forget() in another program may have removed it, and a third made its own since */
	if (snprintf(path, sizeof(path), "%s/%s", dir, device) < (int)sizeof(path) && fstat(g->claim, &ours) == 0 &&
	    lstat(path, &there) == 0 && ours.st_ino == there.st_ino && ours.st_dev == there.st_dev)
		unlink(path);
	close(g->claim);
	free(g);
	return 1;
}

/*
 * The program leaves, or DEVICE is forgotten: what was given goes. NULL: to every device, and the
 * kernel's list is loaded again, without them.
 */
void bts_given_drop(struct bts *b, const char *device)
{
	int lock;

	if (!b->given)
		return;
	lock = lock_keys(b->run);
	if (device)
		take_back(b, device);
	else {
		while (b->given)
			take_back(b, b->given->device);
		if (lock >= 0 && b->index >= 0)
			load_locked(b);
	}
	if (lock >= 0)
		close(lock);
}

/* Until this program ends: a claim with the text of an info file. The caller has the lock. */
static int give(struct bts *b, const char *device, const char *text, size_t len)
{
	struct bts_given *g = calloc(1, sizeof(*g));
	char dir[PATH_LEN];

	if (!g || given_dir(dir, b->run) < 0) {
		free(g);
		return -1;
	}
	take_back(b, device);
	g->claim = bts_claim_data(dir, device, text, len);
	if (g->claim < 0) {
		if (errno == EEXIST)
			bts_fail(EBUSY, "another program has given %s a key", device);
		else
			bts_fail(errno, "%s/%s: %s", dir, device, strerror(errno));
		free(g);
		return -1;
	}
	snprintf(g->device, sizeof(g->device), "%s", device);
	g->next = b->given;
	b->given = g;
	return 0;
}

int bts_set_keys(struct bts *b, const struct bts_peer *peer, const unsigned char *le, const unsigned char *classic, int store)
{
	struct bts_newkeys k = { .n_ltk = le != NULL, .has_lk = classic != NULL };
	char text[TEXT_MAX], device[18];
	uint8_t addr[7];
	size_t len;
	int lock, r = 0;

	if (!peer || !peer->address || bts_addr_parse(peer->address, addr) < 0) {
		bts_fail(EINVAL, "a device's address: AA:BB:CC:DD:EE:FF");
		return -1;
	}
	if (b->helped) {	/* the helper does not do this: who may use Bluetooth may not say which device is which */
		bts_fail(EPERM, "giving a device a key needs root");
		return -1;
	}
	if (peer->random && (addr[5] & 0xc0) != 0xc0) {
		bts_fail(EINVAL, "%s changes: a key is for a device's own address, public or static random", peer->address);
		return -1;
	}
	if (classic && peer->random) {
		bts_fail(EINVAL, "%s is a random address, and classic Bluetooth has only public ones", peer->address);
		return -1;
	}
	if (store && !le && !classic) {
		bts_fail(EINVAL, "no keys to store: bts_forget() removes a device's");
		return -1;
	}
	addr[6] = peer->random ? BDADDR_LE_RANDOM : BDADDR_LE_PUBLIC;
	bts_addr_str(device, addr);
	memcpy(k.peer, addr, 7);
	if (le) {	/* as the kernel has one of Secure Connections, authenticated: for both roles */
		memcpy(k.ltk[0].addr, addr, 7);
		memcpy(k.ltk[0].val, le, 16);
		k.ltk[0].type = 3;
		k.ltk[0].enc_size = 16;
	}
	if (classic) {
		memcpy(k.lk.addr, addr, 6);
		memcpy(k.lk.val, classic, 16);
		k.lk.type = 8;	/* the same, for classic */
	}
	len = (size_t)(keys_text(text, &k) - text);
	lock = lock_keys(b->run);
	if (lock < 0)
		bts_fail(errno == EACCES ? EPERM : errno, "the key lock: %s", strerror(errno));
	else if (!le && !classic) {
		if (take_back(b, device))
			r = b->index >= 0 ? load_locked(b) : 0;
	} else {
		r = store ? place(b->key_dir, b->addr_s, device, text, len) : give(b, device, text, len);
		if (r == 0 && store)
			take_back(b, device);
		/* without an adapter now: loaded when it is back */
		if (r == 0 && b->index >= 0)
			r = load_locked(b);
	}
	explicit_bzero(&k, sizeof(k));
	explicit_bzero(text, sizeof(text));
	if (lock < 0)
		return -1;
	close(lock);
	return r;
}

/*
 * What a bonded device last saw of the GATT table, beside its keys: that it wants to be told of
 * changes (it subscribed to Service Changed), and the table's sum when it was last told or
 * looked. The sum, 0 or more; -1: no such record.
 */
int bts_seen_get(const char *key_dir, const char *adapter, const char *device)
{
	char path[PATH_LEN], text[32];
	ssize_t n;
	int fd;

	snprintf(path, sizeof(path), "%s/%s/%s/gatt", key_dir, adapter, device);
	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return -1;
	n = read(fd, text, sizeof(text) - 1);
	close(fd);
	if (n <= 0)
		return -1;
	text[n] = 0;
	return (int)(strtoul(text, NULL, 16) & 0x7fffffff);
}

/* Write that record, or with SUM below 0 remove it. */
int bts_seen_put(const char *key_dir, const char *adapter, const char *device, int sum)
{
	char path[PATH_LEN], text[32];
	int fd, n, r;

	snprintf(path, sizeof(path), "%s/%s/%s/gatt", key_dir, adapter, device);
	if (sum < 0)
		return unlink(path) < 0 && errno != ENOENT ? -1 : 0;
	mkdir(key_dir, 0700);
	snprintf(path, sizeof(path), "%s/%s", key_dir, adapter);
	mkdir(path, 0700);
	snprintf(path, sizeof(path), "%s/%s/%s", key_dir, adapter, device);
	mkdir(path, 0700);
	snprintf(path, sizeof(path), "%s/%s/%s/gatt", key_dir, adapter, device);
	fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
	if (fd < 0)
		return -1;
	n = snprintf(text, sizeof(text), "%08x\n", (unsigned)sum);
	r = write(fd, text, (size_t)n) == n ? 0 : -1;
	close(fd);
	return r;
}

/* The groups of a key file that hold keys. */
static int key_group(const char *line)
{
	static const char *const groups[] = { "[LinkKey]", "[LongTermKey]", "[PeripheralLongTermKey]", "[SlaveLongTermKey]",
					      "[IdentityResolvingKey]", "[LocalSignatureKey]", "[RemoteSignatureKey]" };
	size_t i;

	for (i = 0; i < sizeof(groups) / sizeof(groups[0]); i++)
		if (!strncmp(line, groups[i], strlen(groups[i])))
			return 1;
	return 0;
}

/*
 * Take the keys out of a device's file in bluetoothd's directory. The file has more than keys
 * (the device's name, what it offers), which is bluetoothd's and stays. 0 also when there was no
 * file or no key in it; -1 when the file could not be written.
 */
static int strip_keys(const char *adapter, const char *device)
{
	char text[INFO_MAX], out[INFO_MAX], path[PATH_LEN], *o = out;
	const char *q, *e;
	int in = 0, had = 0;

	snprintf(path, sizeof(path), "%s/%s/%s/info", BLUEZ_KEYS, adapter, device);
	if (read_info(path, text) < 0)	/* EFBIG: larger than a device's file is, and left alone */
		return errno == ENOENT || errno == ENOTDIR ? 0 : -1;
	for (q = text; *q; q = *e ? e + 1 : e) {
		for (e = q; *e && *e != '\n'; e++)
			;
		if (*q == '[') {
			in = key_group(q);
			had |= in;
		}
		if (!in) {
			memcpy(o, q, (size_t)(e - q));
			o += e - q;
			*o++ = '\n';
		}
	}
	if (!had)
		return 0;
	while (o - out >= 2 && o[-1] == '\n' && o[-2] == '\n')
		o--;
	return write_info(path, out, (size_t)(o - out));
}

/*
 * Remove a device's keys from the files: its file in the key directory, and the keys in its file
 * in bluetoothd's directory, from where they would be loaded again. 0 also when there were none.
 */
int bts_keys_forget(const char *run, const char *key_dir, const char *adapter, const char *device)
{
	char path[PATH_LEN], dir[PATH_LEN];
	int lock = lock_keys(run), r;

	if (lock < 0) {
		bts_fail(errno, "the key lock: %s", strerror(errno));
		return -1;
	}
	beside(dir, run, "keys");	/* one that a running program gave it: it has lost it */
	if (snprintf(path, sizeof(path), "%s/%s", dir, device) < (int)sizeof(path))
		unlink(path);
	snprintf(path, sizeof(path), "%s/%s/%s/info", key_dir, adapter, device);
	r = unlink(path) < 0 && errno != ENOENT ? -1 : 0;
	if (r < 0)
		bts_fail(errno, "%s: %s", path, strerror(errno));
	bts_seen_put(key_dir, adapter, device, -1);	/* what it saw of the GATT table goes with the bond */
	snprintf(path, sizeof(path), "%s/%s/%s", key_dir, adapter, device);
	rmdir(path);
	if (r == 0 && strcmp(key_dir, BLUEZ_KEYS) && strip_keys(adapter, device) < 0) {
		bts_fail(errno, "%s still has the keys of %s, in %s/%s/%s/info, which could not be written: %s", BLUEZ_KEYS, device,
			 BLUEZ_KEYS, adapter, device, strerror(errno));
		r = -1;
	}
	close(lock);
	return r;
}
