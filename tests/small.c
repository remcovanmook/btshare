// SPDX-License-Identifier: BSD-2-Clause
/*
 * A program that uses the library with kinds of item left out (the Makefile's check-small): it
 * has to compile and link. It is not run: it would need an adapter.
 */
#include <stdio.h>

#include <btshare.h>

static void done(struct bts *b, int fd, void *user)
{
	(void)user;
	if (fd >= 0)
		bts_disconnect(b, fd);
}

int main(int argc, char **argv)
{
	struct bts_config config = { .name = "small", .adapter = argc > 1 ? argv[1] : NULL };
	struct bts_target target = { .address = "AA:BB:CC:DD:EE:FF", .transport = BTS_L2CAP, .number = 0x80, .done = done };
	struct bts *b = bts_join(&config);

	if (!b) {
		fprintf(stderr, "%s\n", bts_why());
		return 1;
	}
	if (bts_connect(b, &target) == 0)
		bts_dispatch(b);
	bts_forget(b, target.address);
	bts_leave(b);
	return 0;
}
