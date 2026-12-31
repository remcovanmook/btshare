// SPDX-License-Identifier: BSD-2-Clause
/*
 * Join and leave.
 *
 * A program that joins makes the adapter usable and tidy, and changes nothing else about it: it
 * switches on what is off, loads the keys, and removes what programs that have gone left behind.
 * It never switches anything off, since another program may be using it.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <endian.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/stat.h>
#include <sys/timerfd.h>
#include <unistd.h>

#include "internal.h"

/* Read Info: address (6), version, manufacturer (2), supported settings (4), current settings (4), ... */
int bts_read_info(struct bts *b, unsigned index, uint8_t addr[6], uint32_t *supported, uint32_t *current)
{
	uint8_t info[17];
	size_t n;
	int st = bts_mgmt_cmd(b, index, OP_READ_INFO, NULL, 0, info, sizeof(info), &n);

	if (st || n < sizeof(info))
		return st ? st : -1;
	memcpy(addr, info, 6);
	if (supported)
		*supported = info[9] | info[10] << 8 | info[11] << 16 | (uint32_t)info[12] << 24;
	if (current)
		*current = info[13] | info[14] << 8 | info[15] << 16 | (uint32_t)info[16] << 24;
	return 0;
}

static int sysfs_has(int index)
{
	char path[64];

	snprintf(path, sizeof(path), "/sys/class/bluetooth/hci%d", index);
	return access(path, F_OK) == 0;
}

/*
 * The adapter WANT names ("hciN", an address, or NULL for the first): its index and address into
 * B. An adapter that a program has opened on an HCI user channel is not in the kernel's list,
 * but it is in /sys: that is how "taken" is told from "not there".
 */
static int find_adapter(struct bts *b, const char *want)
{
	uint8_t list[2 + 2 * 32], addr[6], wanted[6];
	size_t n;
	int i, count, by_index = -1, by_addr = 0;

	if (want && !strncmp(want, "hci", 3) && want[3] >= '0' && want[3] <= '9')
		by_index = atoi(want + 3);
	else if (want && bts_addr_parse(want, wanted) == 0)
		by_addr = 1;
	else if (want) {
		bts_fail(ENODEV, "%s: not an adapter (hci0, or its address)", want);
		return -1;
	}
	if (bts_mgmt_cmd(b, HCI_DEV_NONE, OP_READ_INDEX_LIST, NULL, 0, list, sizeof(list), &n) != 0 || n < 2) {
		bts_fail(EIO, "the kernel does not list its Bluetooth adapters");
		return -1;
	}
	count = list[0] | list[1] << 8;
	for (i = 0; i < count && 4 + 2 * (size_t)i <= n; i++) {
		int index = list[2 + 2 * i] | list[3 + 2 * i] << 8;

		if (by_index >= 0 && index != by_index)
			continue;
		if (bts_read_info(b, (unsigned)index, addr, NULL, NULL) != 0 || (by_addr && memcmp(addr, wanted, 6)))
			continue;
		b->index = index;
		memcpy(b->addr, addr, 6);
		bts_addr_str(b->addr_s, addr);
		return 0;
	}
	for (i = by_index >= 0 ? by_index : 0; i <= (by_index >= 0 ? by_index : 31); i++)
		if (!by_addr && sysfs_has(i)) {
			bts_fail(EBUSY, "another program has adapter hci%d to itself (an HCI user channel), "
				 "or its driver is still setting it up", i);
			return -1;
		}
	bts_fail(ENODEV, want ? "no adapter %s" : "no Bluetooth adapter on this machine%s", want ? want : "");
	return -1;
}

int bts_set_on(struct bts *b, unsigned op, const char *what)
{
	uint8_t on = 1, rsp[4];
	size_t n;
	int st = bts_mgmt_cmd(b, (unsigned)b->index, op, &on, 1, rsp, sizeof(rsp), &n);

	if (st == 0 && n == 4)
		b->settings = rsp[0] | rsp[1] << 8 | rsp[2] << 16 | (uint32_t)rsp[3] << 24;
	if (st == ST_PERMISSION_DENIED)
		bts_fail(EPERM, "switching %s on needs root (CAP_NET_ADMIN)", what);
	else if (st)
		bts_fail(EIO, "the adapter does not switch %s on%s", what, op == OP_SET_POWERED ? " (rfkill?)" : "");
	return st ? -1 : 0;
}

/*
 * Is the adapter looked after by a program that does not share it: bluetoothd, or btconsole
 * serve? Both run an SDP server, so PSM 1 is taken, at the adapter's address or at any
 * (bluetoothd's). A program of ours that serves SDP has a record in sdp/ to show for it.
 * 1, 0, or -1: not for this program to find out (the PSM is root's).
 */
static int foreign_once(struct bts *b);

/*
 * The test binds the PSM itself for a moment, so two programs that join at the same moment see
 * each other's test: "taken, and by none of ours" is only believed when it stays that way.
 */
int bts_foreign(struct bts *b)
{
	int i, r = 0;

	for (i = 0; i < 4; i++) {
		r = foreign_once(b);
		if (r != 1)
			break;
		usleep(40000 + (unsigned)(getpid() % 7) * 10000);
	}
	return r;
}

static int foreign_once(struct bts *b)
{
	char dir[PATH_LEN], path[PATH_LEN + 300];
	struct dirent *e;
	int i, taken = 0, ours = 0;
	DIR *d;

	for (i = 0; i < 2 && !taken; i++) {
		struct sockaddr_l2 a = { .l2_family = AF_BLUETOOTH };
		int fd = socket(AF_BLUETOOTH, SOCK_SEQPACKET | SOCK_CLOEXEC, BTPROTO_L2CAP), r, err;

		if (fd < 0)
			return 0;	/* no L2CAP sockets at all: nobody has one */
		a.l2_psm = htole16(1);
		if (i)
			memcpy(a.l2_bdaddr, b->addr, 6);
		r = bind(fd, (struct sockaddr *)&a, sizeof(a));
		err = errno;
		close(fd);
		if (r < 0 && err == EADDRINUSE)
			taken = 1;
		else if (r < 0 && err != EADDRNOTAVAIL)
			return -1;
	}
	if (!taken)
		return 0;
	snprintf(dir, sizeof(dir), "%s/sdp", b->run);
	d = opendir(dir);
	while (d && !ours && (e = readdir(d)))
		if (e->d_name[0] != '.') {
			snprintf(path, sizeof(path), "%s/%s", dir, e->d_name);
			ours = bts_claim_alive(path);
		}
	if (d)
		closedir(d);
	return !ours;
}

static int refuse_foreign(struct bts *b)
{
	if (bts_foreign(b) != 1)
		return 0;
	bts_fail(EADDRINUSE, "bluetoothd, or another program that does not share it, looks after adapter hci%d", b->index);
	return -1;
}

/* Every stored key into the kernel: at the join, and before each connection (another program may have replaced the list). */
int bts_load_keys(struct bts *b)
{
	int fd;

	if (!b->helped)
		return bts_keys_load(b);
	/* the helper loads them: this program cannot read the key files */
	fd = bts_helper("join", b->index, &b->n_keys);
	if (fd < 0)
		return -1;
	close(fd);
	return 0;
}

/*
 * Make the adapter usable: the keys, then what is off and wanted, then power, which is
 * bluetoothd's order, so that the adapter has all of it as it comes up. Only ever on.
 */
int bts_setup(struct bts *b)
{
	uint32_t supported;
	uint8_t addr[6];

	if (bts_read_info(b, (unsigned)b->index, addr, &supported, &b->settings) != 0) {
		bts_fail(EIO, "the kernel does not answer for adapter hci%d", b->index);
		return -1;
	}
	if (b->keys_loaded)
		b->keys_loaded = 0;	/* by the helper, a moment ago */
	else if (bts_load_keys(b) < 0)
		return -1;
	/* one that the adapter has not got is not needed: an LE-only adapter has no simple pairing */
	if ((supported & SET_SSP) && !(b->settings & SET_SSP) && bts_set_on(b, OP_SET_SSP, "simple pairing") < 0)
		return -1;
	if ((supported & SET_LE) && !(b->settings & SET_LE) && bts_set_on(b, OP_SET_LE, "LE") < 0)
		return -1;
	if ((supported & SET_SC) && !(b->settings & SET_SC) && bts_set_on(b, OP_SET_SC, "Secure Connections") < 0)
		return -1;
	if (!(b->settings & SET_POWERED) && bts_set_on(b, OP_SET_POWERED, "the adapter") < 0)
		return -1;
	return 0;
}

/* The claims in SUB whose owners have gone: FN undoes what a claim stood for, then it is removed. */
static void sweep_dir(struct bts *b, const char *sub, void (*fn)(struct bts *b, const char *name))
{
	char dir[PATH_LEN], path[PATH_LEN + 256];
	struct dirent *e;
	DIR *d;
	int fd;

	snprintf(dir, sizeof(dir), "%s/%s", b->run, sub);
	d = opendir(dir);
	if (!d)
		return;
	while ((e = readdir(d))) {
		if (e->d_name[0] == '.')
			continue;
		snprintf(path, sizeof(path), "%s/%s", dir, e->d_name);
		fd = bts_claim_dead(path);
		if (fd < 0)
			continue;
		if (fn)
			fn(b, e->d_name);
		bts_claim_bury(path, fd);
	}
	closedir(d);
}

static void drop_advert(struct bts *b, const char *name)
{
	uint8_t slot = (uint8_t)atoi(name);

	if (slot)	/* 0 would be all of them */
		bts_mgmt_cmd(b, (unsigned)b->index, OP_REMOVE_ADVERTISING, &slot, 1, NULL, 0, NULL);
}

static void drop_monitor(struct bts *b, const char *name)
{
	unsigned h = (unsigned)atoi(name);
	uint8_t handle[2] = { (uint8_t)h, (uint8_t)(h >> 8) };

	if (h)		/* 0 would be all of them */
		bts_mgmt_cmd(b, (unsigned)b->index, OP_REMOVE_ADV_MONITOR, handle, 2, NULL, 0, NULL);
}

/* The socket of a program that is no member any more. */
static void drop_peers(struct bts *b)
{
	char dir[PATH_LEN], path[PATH_LEN + 256], member[PATH_LEN + 256];
	struct dirent *e;
	DIR *d;

	snprintf(dir, sizeof(dir), "%s/peer", b->run);
	d = opendir(dir);
	if (!d)
		return;
	while ((e = readdir(d))) {
		if (e->d_name[0] == '.')
			continue;
		snprintf(member, sizeof(member), "%s/member/%s", b->run, e->d_name);
		if (access(member, F_OK) < 0) {
			snprintf(path, sizeof(path), "%s/%s", dir, e->d_name);
			unlink(path);
		}
	}
	closedir(d);
}

/* Clean up after the programs that have gone without leaving. */
/* ---- the LE connection interval: the shortest that a program wants ---- */

static void interval_apply(struct bts *b)
{
	char dir[PATH_LEN], path[PATH_LEN + 256];
	unsigned min = 0, max = 0;
	struct dirent *e;
	uint8_t cp[10];
	DIR *d;

	if (b->index < 0)
		return;
	snprintf(dir, sizeof(dir), "%s/interval", b->run);
	d = opendir(dir);
	while (d && (e = readdir(d))) {
		uint16_t want[2];
		int fd;

		if (e->d_name[0] == '.')
			continue;
		snprintf(path, sizeof(path), "%s/%s", dir, e->d_name);
		if (bts_claim_alive(path) != 1)
			continue;
		fd = open(path, CLAIM_OPEN);
		if (fd < 0)
			continue;
		if (read(fd, want, sizeof(want)) == (ssize_t)sizeof(want) && want[0] >= 6 && want[0] <= want[1] && want[1] <= 3200 &&
		    (!min || want[0] < min || (want[0] == min && want[1] < max))) {
			min = want[0];
			max = want[1];
		}
		close(fd);
	}
	if (d)
		closedir(d);
	if (!min) {
		if (!b->interval_set)
			return;		/* never changed here: the adapter's is not ours to put back */
		min = 24, max = 40;	/* the kernel's own: 30 to 50 ms */
	}
	b->interval_set = 1;
	cp[0] = 0x17, cp[1] = 0, cp[2] = 2, cp[3] = (uint8_t)min, cp[4] = (uint8_t)(min >> 8);	/* in units of 1.25 ms */
	cp[5] = 0x18, cp[6] = 0, cp[7] = 2, cp[8] = (uint8_t)max, cp[9] = (uint8_t)(max >> 8);
	bts_mgmt_cmd(b, (unsigned)b->index, OP_SET_DEF_SYSTEM_CONFIG, cp, sizeof(cp), NULL, 0, NULL);
}

int bts_le_interval(struct bts *b, unsigned min_ms, unsigned max_ms)
{
	uint16_t want[2] = { (uint16_t)(min_ms * 4 / 5), (uint16_t)(max_ms * 4 / 5) };
	char dir[PATH_LEN];

	if ((min_ms || max_ms) && (want[0] < 6 || want[0] > want[1] || max_ms > 4000)) {
		bts_fail(EINVAL, "an LE connection interval: 7.5 to 4000 ms, the shortest first");
		return -1;
	}
	snprintf(dir, sizeof(dir), "%s/interval", b->run);
	if (b->interval >= 0)
		bts_release(dir, b->name, b->interval);
	b->interval = -1;
	if (min_ms) {
		b->interval = bts_claim_data(dir, b->name, want, sizeof(want));
		if (b->interval < 0) {
			bts_fail(errno, "%s/%s: %s", dir, b->name, strerror(errno));
			return -1;
		}
	}
	b->interval_set = 1;	/* from now on the setting is btshare's programs' */
	interval_apply(b);
	return 0;
}

/* ---- who uses a device: so that a link nobody uses can be ended ---- */

struct bts_use {
	struct bts *b;
	struct bts_use *next;
	int claim, fd;		/* fd: the channel it was recorded for, -1: the program's own doing */
	dev_t dev;		/* which socket FD was when it was recorded: a number is given out again */
	ino_t ino;
	uint8_t addr[7];
	char file[80];
};

/* Is a use of the device on the same kind of link recorded, other than U's own record? */
static int used(struct bts_use *u)
{
	char dir[PATH_LEN], path[PATH_LEN + 256];
	struct dirent *e;
	int yes = 0;
	DIR *d;

	snprintf(dir, sizeof(dir), "%s/use", u->b->run);
	d = opendir(dir);
	while (d && !yes && (e = readdir(d))) {
		/* <device>.<kind of address>.<program>.<number>: classic is kind 0, LE the others */
		if (strncmp(e->d_name, u->file, 17) || strlen(e->d_name) < 20 || !strcmp(e->d_name, u->file) ||
		    (e->d_name[18] == '0') != (u->file[18] == '0'))
			continue;
		snprintf(path, sizeof(path), "%s/%s", dir, e->d_name);
		yes = bts_claim_alive(path) == 1;
	}
	if (d)
		closedir(d);
	return yes;
}

struct bts_use *bts_use_add(struct bts *b, const uint8_t addr[7], int fd)
{
	struct bts_use *u = calloc(1, sizeof(*u));
	char dir[PATH_LEN], device[18];

	if (!u)
		return NULL;
	bts_use_look(b);	/* first: a channel that was closed may have had this descriptor's number */
	u->b = b;
	u->fd = fd;
	if (fd >= 0) {
		struct stat st;

		if (fstat(fd, &st) == 0) {
			u->dev = st.st_dev;
			u->ino = st.st_ino;
		}
		if (!b->use_look)
			b->use_look = bts_now_ms() + USE_LOOK_MS;
	}
	memcpy(u->addr, addr, 7);
	bts_addr_str(device, addr);
	snprintf(u->file, sizeof(u->file), "%s.%u.%s.%u", device, addr[6], b->name, b->use_seq++);
	snprintf(dir, sizeof(dir), "%s/use", b->run);
	u->claim = bts_claim(dir, u->file, b->name);
	if (u->claim < 0) {
		bts_fail(errno, "%s/%s: %s", dir, u->file, strerror(errno));
		free(u);
		return NULL;
	}
	u->next = b->uses;
	b->uses = u;
	return u;
}

/*
 * The channels that the program has closed by itself, with close() and not bts_disconnect(): as
 * many languages do, whose own sockets and files close that way. Nothing tells the library, so
 * it looks: a recorded descriptor that is no longer open, or is another socket now, was closed.
 * Its record ends as bts_disconnect() would have ended it. From bts_dispatch(), and at least
 * every USE_LOOK_MS while there is a channel to look at.
 */
void bts_use_look(struct bts *b)
{
	struct bts_use *u;
	struct stat st;
	int any;

again:
	any = 0;
	for (u = b->uses; u; u = u->next) {
		if (u->fd < 0)
			continue;
		if (fstat(u->fd, &st) < 0 || st.st_dev != u->dev || st.st_ino != u->ino) {
			bts_use_end(u, 1);
			goto again;
		}
		any = 1;
	}
	b->use_look = any ? bts_now_ms() + USE_LOOK_MS : 0;
}

int64_t bts_use_due(struct bts *b)
{
	return b->use_look;
}

/* Take a use back. END_LINK: and when no other is recorded, end the device's link. */
void bts_use_end(struct bts_use *u, int end_link)
{
	struct bts *b = u->b;
	struct bts_use **at;
	char dir[PATH_LEN];

	for (at = &b->uses; *at && *at != u; at = &(*at)->next)
		;
	if (*at)
		*at = u->next;
	snprintf(dir, sizeof(dir), "%s/use", b->run);
	bts_release(dir, u->file, u->claim);
	if (end_link && b->index >= 0 && !used(u))
		bts_mgmt_cmd(b, (unsigned)b->index, OP_DISCONNECT, u->addr, 7, NULL, 0, NULL);
	free(u);
}

/* A channel that btshare handed out is closed: its record. 1 when there was one. */
int bts_use_fd(struct bts *b, int fd)
{
	struct bts_use *u;

	for (u = b->uses; u; u = u->next)
		if (u->fd == fd) {
			bts_use_end(u, 1);
			return 1;
		}
	return 0;
}

struct bts_use *bts_use(struct bts *b, const struct bts_peer *peer, int classic)
{
	uint8_t addr[7];

	if (!peer || bts_addr_parse(peer->address, addr) < 0) {
		bts_fail(EINVAL, "a device's address: AA:BB:CC:DD:EE:FF");
		return NULL;
	}
	addr[6] = (uint8_t)(classic ? BDADDR_BREDR : peer->random ? BDADDR_LE_RANDOM : BDADDR_LE_PUBLIC);
	return bts_use_add(b, addr, -1);
}

void bts_unuse(struct bts_use *use)
{
	if (use)
		bts_use_end(use, 1);
}

void bts_drop_use(struct bts_use *use)
{
	if (use)
		bts_use_end(use, 0);
}

/* A program that had a wish has gone without taking it back: the adapter's interval is still its doing. */
static void drop_interval(struct bts *b, const char *name)
{
	(void)name;
	b->interval_set = 1;
}

void bts_sweep(struct bts *b)
{
	sweep_dir(b, "adv", drop_advert);
	sweep_dir(b, "monitor", drop_monitor);
	sweep_dir(b, "sdp", NULL);
	sweep_dir(b, "gatt", NULL);
	sweep_dir(b, "use", NULL);
	sweep_dir(b, "interval", drop_interval);
	sweep_dir(b, "member", NULL);
	drop_peers(b);
	interval_apply(b);	/* a program that wanted a short one may have gone */
}

/*
 * The adapter's directory and what is in it. GROUP 0 or more: the directories are for that group
 * to write in (the helper does this, for the group that may run it), also where they exist.
 */
/*
 * Make the directory NAME in AT, if it is not there, and open it. A link in its place is not
 * followed: who may write in AT does not choose what is changed here.
 */
static int dir_at(int at, const char *name, int follow)
{
	int fd;

	if (mkdirat(at, name, 0755) < 0 && errno != EEXIST)
		return -1;
	fd = openat(at, name, O_RDONLY | O_DIRECTORY | O_CLOEXEC | (follow ? 0 : O_NOFOLLOW));
	if (fd < 0 && errno == ELOOP)
		errno = ENOTDIR;
	return fd;
}

/*
 * The directories of an adapter. GROUP >= 0, from the helper, which is root: they are made the
 * group's to write in. The one above them all stays root's, so that no member can put another
 * directory, or a link, in an adapter's place. Owner and mode are set on the open directory,
 * never by name: the names below are in directories that the group writes in.
 */
int bts_dirs(struct bts *b, const char *run_dir, long group)
{
	static const char *const subs[] = { "member", "adv", "monitor", "sdp", "gatt", "peer", "use", "interval" };
	const char *what = run_dir;
	int top = -1, ad = -1, fd, e;
	size_t i;

	if (snprintf(b->run, sizeof(b->run), "%s/%s", run_dir, b->addr_s) >= (int)sizeof(b->run)) {
		bts_fail(ENAMETOOLONG, "%s: too long", run_dir);
		return -1;
	}
	top = dir_at(AT_FDCWD, run_dir, group < 0);
	if (top < 0 || (group >= 0 && (fchown(top, 0, 0) < 0 || fchmod(top, 0755) < 0)))
		goto fail;
	what = b->run;
	ad = dir_at(top, b->addr_s, 0);
	if (ad < 0 || (group >= 0 && (fchown(ad, 0, (gid_t)group) < 0 || fchmod(ad, 02775) < 0)))
		goto fail;
	for (i = 0; i < sizeof(subs) / sizeof(subs[0]); i++) {
		fd = dir_at(ad, subs[i], 0);
		if (fd < 0 || (group >= 0 && (fchown(fd, 0, (gid_t)group) < 0 || fchmod(fd, 02775) < 0))) {
			e = errno;
			if (fd >= 0)
				close(fd);
			errno = e;
			goto fail;
		}
		close(fd);
	}
	close(ad);
	close(top);
	return 0;
fail:
	e = errno;
	bts_fail(e == EACCES ? EPERM : e, e == EACCES ? "%s: joining an adapter needs root" : "%s: %s", what, strerror(e));
	if (ad >= 0)
		close(ad);
	if (top >= 0)
		close(top);
	errno = e == EACCES ? EPERM : e;
	return -1;
}

static int name_ok(const char *s)
{
	size_t n = 0;

	for (; s && s[n]; n++)
		if (!(s[n] >= 'a' && s[n] <= 'z') && !(s[n] >= 'A' && s[n] <= 'Z') && !(s[n] >= '0' && s[n] <= '9') &&
		    s[n] != '_' && s[n] != '-')
			return 0;
	return n >= 1 && n <= NAME_MAX_LEN;
}

struct bts *bts_join(const struct bts_config *c)
{
	struct epoll_event ev = { .events = EPOLLIN };
	char dir[PATH_LEN + 16];
	struct bts *b;
	int e;

	if (!c || !name_ok(c->name)) {
		bts_fail(EINVAL, "a program's name: letters, digits, - and _, at most %d", NAME_MAX_LEN);
		return NULL;
	}
	b = calloc(1, sizeof(*b));
	if (!b)
		return NULL;
	b->mgmt = b->ep = b->member = b->timer = b->watch = b->interval = -1;
	b->index = -1;
	b->events = c->events;
	b->user = c->user;
	strcpy(b->name, c->name);
	if (snprintf(b->key_dir, sizeof(b->key_dir), "%s", c->key_dir ? c->key_dir : KEY_DIR) >= (int)sizeof(b->key_dir)) {
		bts_fail(ENAMETOOLONG, "the key directory's name is too long");
		goto fail;
	}
	b->mgmt = bts_mgmt_open();
	if (b->mgmt < 0 || find_adapter(b, c->adapter) < 0)
		goto fail;
	/*
	 * Not root: the socket just opened may only look. The helper, for those who may run it,
	 * makes the directories, loads the keys and passes a socket that may do everything.
	 */
	if (geteuid() != 0) {
		int fd;

		if (c->run_dir || c->key_dir) {
			bts_fail(EPERM, "directories of your own need root: the helper uses the standard ones");
			goto fail;
		}
		fd = bts_helper("join", b->index, &b->n_keys);
		if (fd < 0)
			goto fail;
		close(b->mgmt);
		b->keys_loaded = 1;
		b->mgmt = fd;
		b->helped = 1;
	}
	/* before anything is made or changed: is the adapter another program's that does not share? */
	snprintf(b->run, sizeof(b->run), "%s/%s", c->run_dir ? c->run_dir : RUN_DIR, b->addr_s);
	if (!b->helped && refuse_foreign(b) < 0)
		goto fail;
	if (bts_dirs(b, c->run_dir ? c->run_dir : RUN_DIR, -1) < 0)
		goto fail;

	snprintf(dir, sizeof(dir), "%s/member", b->run);
	b->member = bts_claim(dir, b->name, b->name);
	if (b->member < 0) {
		if (errno == EEXIST)
			bts_fail(EEXIST, "a program named \"%s\" has joined adapter %s already", b->name, b->addr_s);
		else
			bts_fail(errno == EACCES ? EPERM : errno, "%s: %s", dir, strerror(errno));
		goto fail;
	}
	if (bts_setup(b) < 0)
		goto fail;
	bts_sweep(b);

	b->ep = epoll_create1(EPOLL_CLOEXEC);
	b->timer = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC | TFD_NONBLOCK);
	if (b->ep < 0 || b->timer < 0 || epoll_ctl(b->ep, EPOLL_CTL_ADD, b->mgmt, &ev) < 0 ||
	    epoll_ctl(b->ep, EPOLL_CTL_ADD, b->timer, &ev) < 0) {
		bts_fail(errno, "epoll: %s", strerror(errno));
		goto fail;
	}
	b->pending = 0;		/* what happened during the join is the join */
	return b;
fail:
	e = errno;
	bts_leave(b);
	errno = e;
	return NULL;
}

void bts_leave(struct bts *b)
{
	char dir[PATH_LEN + 16];

	if (!b)
		return;
	bts_gatt_drop(b);	/* first: it hands the GATT server's place to another program, with what is connected */
	while (b->uses)
		bts_use_end(b->uses, 0);	/* the program's channels close with it: the kernel ends what is left unused */
	if (b->interval >= 0) {
		bts_le_interval(b, 0, 0);	/* and the adapter gets what the others want */
	}
	bts_gattc_drop(b);
	bts_connect_drop(b);
	while (b->items)
		bts_remove(b->items);
	free(b->gatt);
	b->gatt = NULL;
	bts_pair_drop(b);
	bts_sdp_drop(b);
	bts_given_drop(b, NULL);
	free(b->reports);
	if (b->watch >= 0)
		close(b->watch);
	if (b->timer >= 0)
		close(b->timer);
	if (b->member >= 0) {
		snprintf(dir, sizeof(dir), "%s/member", b->run);
		bts_release(dir, b->name, b->member);
	}
	if (b->ep >= 0)
		close(b->ep);
	if (b->mgmt >= 0)
		close(b->mgmt);
	free(b);
}

int bts_abi(void)
{
	return BTS_ABI;
}

int bts_fd(struct bts *b)
{
	return b->ep;
}

const char *bts_adapter(const struct bts *b)
{
	return b->addr_s;
}

int bts_index(const struct bts *b)
{
	return b->index;
}

int bts_keys(const struct bts *b)
{
	return b->n_keys;
}

static void key_from(struct bts_key *k, unsigned bits)
{
	k->present = !!(bits & BTS_KEY_PRESENT);
	k->authenticated = !!(bits & BTS_KEY_AUTH);
	k->secure_connections = !!(bits & BTS_KEY_SC);
	k->size = k->present ? bits >> 8 & 0xff : 0;
}

int bts_device_keys(struct bts *b, const char *address, struct bts_device_keys *keys)
{
	uint8_t peer[6];
	char device[18];
	int bits = 0;

	memset(keys, 0, sizeof(*keys));
	if (!address || bts_addr_parse(address, peer) < 0) {
		bts_fail(EINVAL, "a device's address: AA:BB:CC:DD:EE:FF");
		return -1;
	}
	bts_addr_str(device, peer);
	if (!b->helped)
		bits = (int)bts_keys_of(b->run, b->key_dir, b->addr_s, device);
	else if (bts_helper_ask("keys", b->index, device, NULL, 0, &bits) < 0) {
		bts_fail(EPERM, "the helper did not say what keys %s has", device);
		return -1;
	}
	key_from(&keys->classic, (unsigned)bits & 0xffff);
	key_from(&keys->le, (unsigned)bits >> 16);
	return 0;
}

/*
 * An event from the kernel that is no answer to a command. It may arrive while a command waits
 * for its answer, so nothing is sent from here: what there is to do waits for bts_dispatch().
 */
void bts_mgmt_event(struct bts *b, unsigned ev, unsigned index, const uint8_t *p, size_t n)
{
	uint32_t now;

	/* the socket hears every adapter of the machine: only ours counts */
	if (ev != EV_INDEX_ADDED && (int)index != b->index)
		return;
	switch (ev) {
	case EV_INDEX_REMOVED:
		if ((int)index == b->index) {
			b->index = -1;
			b->pending |= 1u << BTS_ADAPTER_GONE;
		}
		break;
	case EV_INDEX_ADDED:	/* after its driver's setup; a USB reset can give it another number */
		if (b->index < 0 && b->n_added < (int)(sizeof(b->added) / sizeof(b->added[0])))
			b->added[b->n_added++] = (uint16_t)index;
		break;
	case EV_NEW_SETTINGS:
		if ((int)index != b->index || n < 4)
			break;
		now = p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24;
		if ((b->settings & SET_POWERED) && !(now & SET_POWERED))
			b->pending |= 1u << BTS_ADAPTER_OFF;
		if (!(b->settings & SET_POWERED) && (now & SET_POWERED))
			b->pending |= 1u << BTS_ADAPTER_ON;
		b->settings = now;
		break;
	default:
		if ((ev == EV_DEVICE_CONNECTED || ev == EV_DEVICE_DISCONNECTED) && n >= 7 && b->events && b->events->link &&
		    b->n_links < (int)(sizeof(b->links) / sizeof(b->links[0]))) {
			memcpy(b->links[b->n_links].addr, p, 7);
			b->links[b->n_links++].up = ev == EV_DEVICE_CONNECTED;
		}
		bts_advert_event(b, ev, p, n);
		bts_scan_event(b, ev, p, n);
		bts_connect_event(b, ev, p, n);
		bts_pair_event(b, ev, p, n);
		break;
	}
}

int bts_dispatch(struct bts *b)
{
	static const enum bts_adapter_state order[] = { BTS_ADAPTER_GONE, BTS_ADAPTER_BACK, BTS_ADAPTER_OFF, BTS_ADAPTER_ON };
	int r;
	struct bts_item *it;
	unsigned pending, handled = 0;
	uint8_t addr[6];
	size_t i;

	/* each event by itself, so that the devices of a scan reach the program before the queue is full */
	while ((r = bts_mgmt_read_one(b)) > 0)
		bts_scan_deliver(b);

	/* an adapter has appeared while ours was gone: is it ours? */
	while (b->n_added) {
		unsigned index = b->added[--b->n_added];

		if (b->index >= 0 || bts_read_info(b, index, addr, NULL, NULL) != 0 || memcmp(addr, b->addr, 6))
			continue;
		b->index = (int)index;
		b->n_added = 0;
		bts_setup(b);
		/* what was switched on for the program's items is off on an adapter that is new */
		if (b->set_connectable && (b->settings & SET_BREDR) && !(b->settings & SET_CONNECTABLE))
			bts_set_on(b, OP_SET_CONNECTABLE, "connectable");
		bts_pair_again(b);
		b->pending |= 1u << BTS_ADAPTER_BACK;
		b->pending &= ~(1u << BTS_ADAPTER_ON);	/* the setup's own doing */
	}
	/*
	 * The adapter is another than it was: what was added is added again, or is down until it can
	 * be. The work sends commands, and an event that arrives while one waits for its answer may
	 * change the adapter again: so until nothing new has come.
	 */
	do {
		unsigned fresh = b->pending & ~handled;

		handled |= fresh;
		if (fresh) {
			if (fresh & (1u << BTS_ADAPTER_GONE | 1u << BTS_ADAPTER_BACK))
				bts_watch_close(b);	/* it may have another number now */
			bts_advert_again(b);
			bts_scan_again(b, !!(fresh & (1u << BTS_ADAPTER_GONE | 1u << BTS_ADAPTER_BACK)));
		}
		bts_advert_work(b);
		bts_scan_work(b);
		bts_listen_work(b);
		bts_pair_work(b);
		bts_sdp_work(b);
		bts_gatt_work(b);
		bts_gattc_work(b);
		bts_connect_work(b);
		bts_use_look(b);
		bts_arm(b);
	} while (b->pending & ~handled);
	bts_scan_deliver(b);

	pending = b->pending;
	b->pending = 0;
	for (i = 0; i < sizeof(order) / sizeof(order[0]); i++)
		if ((pending & 1u << order[i]) && b->events && b->events->adapter)
			b->events->adapter(b, order[i], b->user);
	while (b->n_links) {	/* in the order they happened */
		struct bts_peer peer;
		char address[18];
		int up = b->links[0].up;

		bts_addr_str(address, b->links[0].addr);
		peer.address = address;
		peer.random = b->links[0].addr[6] == BDADDR_LE_RANDOM;
		memmove(b->links, b->links + 1, (size_t)--b->n_links * sizeof(b->links[0]));
		b->events->link(b, &peer, up, b->user);
	}
	/* a notice may remove items, its own too: start again after each */
	for (it = b->items; it; it = it ? it->next : b->items)
		if (it->state != it->told) {
			it->told = it->state;
			if (it->notice) {
				it->notice(it, it->state, it->user);
				it = NULL;
			}
		}
	return r;
}
