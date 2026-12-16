// SPDX-License-Identifier: BSD-2-Clause
/*
 * btshare-helper: what a program that is not root needs done for it (src/helper.c).
 *
 *   btshare-helper join N     make the directories, load the keys of adapter hciN into the
 *                             kernel, and pass a management socket that may change things
 *   btshare-helper watch N    pass the socket that watches hciN's answers about advertising
 *
 * The socket is passed over file descriptor 3, which the library sets up. The helper is
 * installed setuid root and executable by one group: those who may run it may use Bluetooth,
 * and nothing else of root's. It takes one number from its caller, and no file names. The
 * directories it makes are for the group of its own file.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "../src/internal.h"

static int fail(const char *what)
{
	fprintf(stderr, "btshare-helper: %s%s%s\n", what, *bts_why() ? ": " : "", bts_why());
	return 1;
}

int main(int argc, char **argv)
{
	struct bts b = { .mgmt = -1, .ep = -1, .member = -1, .timer = -1, .watch = -1 };
	struct stat self;
	char *end;
	long n;
	int fd;

	/* a setuid program starts with what its caller gave it: take none of it */
	if (clearenv() != 0)
		return 1;
	umask(022);
	for (fd = 0; fd < 3; fd++)
		if (fcntl(fd, F_GETFD) < 0 && open("/dev/null", O_RDWR) != fd)
			return 1;
	if (argc != 3 || (n = strtol(argv[2], &end, 10), *end || end == argv[2] || n < 0 || n > 0xfffe)) {
		fprintf(stderr, "btshare-helper: this is run by programs that use btshare, not by hand\n");
		return 2;
	}
	bts_fail(0, "%s", "");
	if (!strcmp(argv[1], "watch")) {
		fd = bts_watch_socket((int)n);
		if (fd < 0 || bts_send_fd(3, fd, 0) < 0)
			return fail("the socket for the adapter's answers");
		return 0;
	}
	if (strcmp(argv[1], "join"))
		return 2;

	b.index = (int)n;
	b.mgmt = bts_mgmt_open();
	if (b.mgmt < 0)
		return fail("the management socket");
	if (bts_read_info(&b, (unsigned)n, b.addr, NULL, &b.settings) != 0)
		return fail("no such adapter");
	bts_addr_str(b.addr_s, b.addr);
	snprintf(b.key_dir, sizeof(b.key_dir), "%s", KEY_DIR);
	if (stat("/proc/self/exe", &self) < 0)
		return fail("/proc/self/exe");
	if (bts_dirs(&b, RUN_DIR, (long)self.st_gid) < 0 || bts_keys_load(&b) < 0)
		return fail("the join");
	if (bts_send_fd(3, b.mgmt, b.n_keys) < 0)
		return fail("passing the socket");
	return 0;
}
