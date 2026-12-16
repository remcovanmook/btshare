// SPDX-License-Identifier: BSD-2-Clause
/*
 * The record of a channel that the library handed out, when the program closes the channel by
 * itself and does not call bts_disconnect(): the library notices. Needs no Bluetooth: a socket
 * of another kind stands for the channel.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "../src/internal.h"

static int failed;
#define CHECK(what, cond) do { if (!(cond)) { printf("FAIL: %s\n", what); failed = 1; } else printf("ok: %s\n", what); } while (0)

static int records(const struct bts *b)
{
	char dir[PATH_LEN + 8];
	struct dirent *e;
	int n = 0;
	DIR *d;

	snprintf(dir, sizeof(dir), "%s/use", b->run);
	d = opendir(dir);
	while (d && (e = readdir(d)))
		n += e->d_name[0] != '.';
	if (d)
		closedir(d);
	return n;
}

int main(void)
{
	static const uint8_t one[7] = { 1, 2, 3, 4, 5, 6, 1 }, two[7] = { 6, 5, 4, 3, 2, 1, 1 };
	char dir[] = "/tmp/btshare-use-XXXXXX", cmd[80];
	struct bts b;
	int sv[2], other[2], again;

	memset(&b, 0, sizeof(b));
	b.mgmt = b.ep = b.member = b.timer = b.watch = b.interval = -1;
	b.index = -1;	/* no adapter: nothing is asked of the kernel */
	strcpy(b.name, "test");
	strcpy(b.addr_s, "AA:BB:CC:DD:EE:FF");
	if (!mkdtemp(dir) || bts_dirs(&b, dir, -1) < 0 || socketpair(AF_UNIX, SOCK_STREAM, 0, sv) < 0 ||
	    socketpair(AF_UNIX, SOCK_STREAM, 0, other) < 0)
		return 1;

	CHECK("a channel is recorded", bts_use_add(&b, one, sv[0]) && records(&b) == 1);
	bts_use_look(&b);
	CHECK("and stays while it is open, with a time to look again", records(&b) == 1 && bts_use_due(&b) > 0);
	close(sv[0]);
	bts_use_look(&b);
	CHECK("closed by the program itself: the record ends", records(&b) == 0 && !b.uses);
	CHECK("with no channel left there is nothing to look at", bts_use_due(&b) == 0);

	/* the number of a closed descriptor is given out again: the record is not taken for the new socket's */
	bts_use_add(&b, one, other[0]);
	close(other[0]);
	again = dup(sv[1]);
	CHECK("the descriptor's number is in use again", again == other[0]);
	bts_use_look(&b);
	CHECK("by another socket: the record ends all the same", records(&b) == 0);

	/* and a new channel with that number does not find the old record in its way */
	bts_use_add(&b, one, other[1]);
	close(other[1]);
	again = dup(sv[1]);
	CHECK("a new channel on the number of a closed one", again == other[1] && bts_use_add(&b, two, again) && records(&b) == 1);
	bts_disconnect(&b, again);
	CHECK("bts_disconnect() ends the new one's record", records(&b) == 0 && !b.uses);

	snprintf(cmd, sizeof(cmd), "rm -rf %s", dir);
	if (system(cmd))
		return 1;
	return failed;
}
