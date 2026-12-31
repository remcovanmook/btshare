// SPDX-License-Identifier: BSD-2-Clause
/*
 * bts_set_keys(): keys that a program gives a device, stored or for as long as it runs, and what
 * another program's load makes of them. Needs no Bluetooth: a child stands for the kernel, takes
 * the lists of keys and keeps the last of each. The keys here are made up.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "../src/internal.h"

static int failed;
#define CHECK(what, cond) do { if (!(cond)) { printf("FAIL: %s (%s)\n", what, bts_why()); failed = 1; } else printf("ok: %s\n", what); } while (0)

#define ADAPTER "AA:AA:AA:AA:AA:AA"
#define DEVICE "11:22:33:44:55:66"
static const uint8_t K1[16] = "first LE key 16", K2[16] = "second LE key16", KC[16] = "a classic key16";

/* What the "kernel" has: shared with the child that answers. */
static struct kernel {
	int n_lk, n_ltk, loads, refuse;
	struct link_key lk[8];
	struct ltk ltk[8];
} *kernel;

static void answer(int fd)
{
	uint8_t c[2048], a[9] = { 1, 0 };
	ssize_t n;

	while ((n = read(fd, c, sizeof(c))) >= 6) {
		unsigned op = c[0] | c[1] << 8;

		a[8] = 0;
		if (op == OP_LOAD_LTKS) {
			kernel->n_ltk = c[6] | c[7] << 8;
			memcpy(kernel->ltk, c + 8, (size_t)n - 8);
			kernel->loads++;
			a[8] = (uint8_t)kernel->refuse;
		} else if (op == OP_LOAD_LINK_KEYS) {
			kernel->n_lk = c[7] | c[8] << 8;
			memcpy(kernel->lk, c + 9, (size_t)n - 9);
		}
		memcpy(a + 2, c + 2, 2);
		a[4] = 3, a[5] = 0;
		memcpy(a + 6, c, 2);
		if (write(fd, a, 9) != 9)
			break;
	}
	_exit(0);
}

static void program(struct bts *b, const char *name, const char *run, const char *keys)
{
	int sv[2];

	memset(b, 0, sizeof(*b));
	b->ep = b->member = b->timer = b->watch = b->interval = -1;
	b->index = 0;
	strcpy(b->name, name);
	strcpy(b->addr_s, ADAPTER);
	snprintf(b->key_dir, sizeof(b->key_dir), "%s", keys);
	if (bts_dirs(b, run, -1) < 0 || socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv) < 0)
		exit(1);
	if (fork() == 0) {
		close(sv[0]);
		answer(sv[1]);
	}
	close(sv[1]);
	b->mgmt = sv[0];
}

static const struct ltk *ltk_of(const char *device)
{
	uint8_t a[6];
	int i;

	bts_addr_parse(device, a);
	for (i = 0; i < kernel->n_ltk; i++)
		if (!memcmp(kernel->ltk[i].addr, a, 6))
			return &kernel->ltk[i];
	return NULL;
}

static int has(const char *device, const uint8_t key[16])
{
	const struct ltk *k = ltk_of(device);

	return k && !memcmp(k->val, key, 16);
}

int main(void)
{
	static struct bts one, two;
	char run[] = "/tmp/btshare-run-XXXXXX", keys[] = "/tmp/btshare-keys-XXXXXX", theirs[] = "/tmp/btshare-bluez-XXXXXX";
	char path[600], cmd[200];
	struct bts_peer dev = { .address = DEVICE }, fixed = { .address = "C1:22:33:44:55:66", .random = 1 },
			moving = { .address = "41:22:33:44:55:66", .random = 1 }, junk = { .address = "nonsense" };
	struct bts_device_keys dk;
	const struct ltk *k;
	struct stat st;
	int status, was;
	pid_t pid;

	setvbuf(stdout, NULL, _IONBF, 0);	/* the children have a copy of what is in it */
	kernel = mmap(NULL, sizeof(*kernel), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	if (kernel == MAP_FAILED || !mkdtemp(run) || !mkdtemp(keys) || !mkdtemp(theirs))
		return 1;
	bts_bluez_keys = theirs;
	program(&one, "one", run, keys);
	program(&two, "two", run, keys);

	/* for as long as the program runs */
	CHECK("an LE key for a device, not stored", bts_set_keys(&one, &dev, K1, NULL, 0) == 0);
	k = ltk_of(DEVICE);
	CHECK("the kernel has it, as an authenticated key of Secure Connections",
	      has(DEVICE, K1) && kernel->n_ltk == 1 && k->type == 3 && k->enc_size == 16 && !k->ediv && !k->rand && !k->central &&
	      k->addr[6] == BDADDR_LE_PUBLIC);
	snprintf(path, sizeof(path), "%s/" ADAPTER "/" DEVICE, keys);
	CHECK("the key directory does not", access(path, F_OK) < 0);
	snprintf(path, sizeof(path), "%s/." ADAPTER ".keys", run);
	CHECK("where it is, only its owner may look", stat(path, &st) == 0 && (st.st_mode & 07777) == 0700);
	CHECK("another program's load keeps it", bts_keys_load(&two) == 0 && has(DEVICE, K1));
	CHECK("and that program is told of it", bts_device_keys(&two, DEVICE, &dk) == 0 && dk.le.present && dk.le.authenticated &&
	      dk.le.secure_connections && dk.le.size == 16 && !dk.classic.present);
	CHECK("another program cannot give the device another key", bts_set_keys(&two, &dev, K2, NULL, 0) < 0 && errno == EBUSY && has(DEVICE, K1));
	CHECK("its own program can", bts_set_keys(&one, &dev, K2, NULL, 0) == 0 && has(DEVICE, K2) && kernel->n_ltk == 1);
	CHECK("a second device beside it", bts_set_keys(&one, &fixed, K1, NULL, 0) == 0 && has(fixed.address, K1) && has(DEVICE, K2) &&
	      ltk_of(fixed.address)->addr[6] == BDADDR_LE_RANDOM);
	CHECK("no key at all: taken back, the other stays", bts_set_keys(&one, &dev, NULL, NULL, 0) == 0 && !ltk_of(DEVICE) && has(fixed.address, K1));
	was = kernel->loads;
	CHECK("taken back again: nothing to do", bts_set_keys(&one, &dev, NULL, NULL, 0) == 0 && kernel->loads == was);
	CHECK("taken back by a program that did not give it: it stays",
	      bts_set_keys(&two, &fixed, NULL, NULL, 0) == 0 && bts_keys_load(&two) == 0 && has(fixed.address, K1));

	/* stored */
	CHECK("a key that is stored", bts_set_keys(&one, &dev, K1, KC, 1) == 0 && has(DEVICE, K1) && kernel->n_lk == 1 &&
	      kernel->lk[0].type == 8 && !memcmp(kernel->lk[0].val, KC, 16) && kernel->lk[0].addr[6] == BDADDR_BREDR);
	snprintf(path, sizeof(path), "%s/" ADAPTER "/" DEVICE "/info", keys);
	CHECK("its file is the owner's alone", stat(path, &st) == 0 && (st.st_mode & 07777) == 0600);
	CHECK("over it, one for as long as the program runs: of both kinds, only that",
	      bts_set_keys(&two, &dev, K2, NULL, 0) == 0 && has(DEVICE, K2) && kernel->n_lk == 0 && kernel->n_ltk == 2);
	CHECK("taken back: the stored ones again", bts_set_keys(&two, &dev, NULL, NULL, 0) == 0 && has(DEVICE, K1) && kernel->n_lk == 1);
	CHECK("stored over them, for LE only: the classic one goes",
	      bts_set_keys(&one, &dev, K2, NULL, 1) == 0 && has(DEVICE, K2) && kernel->n_lk == 0 &&
	      bts_device_keys(&one, DEVICE, &dk) == 0 && dk.le.present && !dk.classic.present);
	bts_set_keys(&one, &dev, K1, NULL, 0);
	CHECK("stored by the program that had given it one: the stored one counts",
	      bts_set_keys(&one, &dev, K2, NULL, 1) == 0 && has(DEVICE, K2) && kernel->n_ltk == 2);

	/* forgetting */
	bts_set_keys(&one, &dev, K1, NULL, 0);
	CHECK("another program forgets the device: the stored key goes, and the given one",
	      bts_forget(&two, DEVICE) == 0 && bts_keys_load(&two) == 0 && !ltk_of(DEVICE));
	CHECK("it gives the device a key itself", bts_set_keys(&two, &dev, K2, NULL, 0) == 0 && has(DEVICE, K2));
	CHECK("which the first program does not take away when it takes back its own",
	      bts_set_keys(&one, &dev, NULL, NULL, 0) == 0 && has(DEVICE, K2) && bts_device_keys(&one, DEVICE, &dk) == 0 && dk.le.present);
	bts_forget(&two, DEVICE);

	/* a program that ends */
	pid = fork();
	if (pid == 0) {
		static struct bts gone;

		program(&gone, "gone", run, keys);
		_exit(bts_set_keys(&gone, &dev, K1, NULL, 0) == 0 && has(DEVICE, K1) ? 0 : 1);	/* as if killed */
	}
	CHECK("a program that gives a key and is killed", waitpid(pid, &status, 0) == pid && status == 0);
	CHECK("the device has none now", bts_device_keys(&one, DEVICE, &dk) == 0 && !dk.le.present);
	snprintf(path, sizeof(path), "%s/." ADAPTER ".keys/" DEVICE, run);
	CHECK("the next load leaves it out, and removes what was left", bts_keys_load(&one) == 0 && !ltk_of(DEVICE) && access(path, F_OK) < 0);
	bts_set_keys(&one, &dev, K1, NULL, 0);
	bts_given_drop(&one, NULL);
	CHECK("a program that leaves: its keys are out of the kernel at once", kernel->n_ltk == 0 && !one.given);

	/* what is refused */
	CHECK("a device that changes its address", bts_set_keys(&one, &moving, K1, NULL, 0) < 0 && errno == EINVAL);
	CHECK("a classic key for a random address", bts_set_keys(&one, &fixed, NULL, KC, 0) < 0 && errno == EINVAL);
	CHECK("no address", bts_set_keys(&one, &junk, K1, NULL, 0) < 0 && errno == EINVAL && bts_set_keys(&one, NULL, K1, NULL, 0) < 0);
	CHECK("no keys, to be stored", bts_set_keys(&one, &dev, NULL, NULL, 1) < 0 && errno == EINVAL);
	one.helped = 1;
	CHECK("a program that is not root", bts_set_keys(&one, &dev, K1, NULL, 0) < 0 && errno == EPERM);
	one.helped = 0;
	kernel->refuse = ST_PERMISSION_DENIED;
	CHECK("the kernel's refusal is a failure", bts_set_keys(&one, &dev, K1, NULL, 0) < 0 && errno == EPERM);
	kernel->refuse = 0;
	bts_given_drop(&one, NULL);
	one.index = -1;
	was = kernel->loads;
	CHECK("while the adapter is gone it is kept, for when it is back",
	      bts_set_keys(&one, &dev, K1, NULL, 0) == 0 && kernel->loads == was && bts_keys_load(&two) == 0 && has(DEVICE, K1));

	close(one.mgmt);
	close(two.mgmt);
	snprintf(cmd, sizeof(cmd), "rm -rf %s %s %s", run, keys, theirs);
	if (system(cmd))
		return 1;
	return failed;
}
