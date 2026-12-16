// SPDX-License-Identifier: BSD-2-Clause
/*
 * For the fuzz targets (tests/fuzz_*.c, "make fuzz"): each is a program that libFuzzer calls with
 * made-up input, again and again, with the sanitizers watching. A target includes the source file
 * it tests, so that it reaches the functions that take bytes from a device, with no Bluetooth.
 *
 * An input for a target that takes packets is a row of them: two bytes of length, then the packet.
 */
#include <fcntl.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <unistd.h>

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

/* The next packet of the input, at most MAX long: its length, or -1 at the end. */
static inline int fuzz_packet(const uint8_t **data, size_t *size, const uint8_t **p, size_t max)
{
	size_t n;

	if (*size < 2)
		return -1;
	n = ((*data)[0] | (size_t)(*data)[1] << 8) % (max + 1);
	*data += 2;
	*size -= 2;
	if (n > *size)
		n = *size;
	*p = *data;
	*data += n;
	*size -= n;
	return (int)n;
}

#ifdef FUZZ_ADAPTER
/* A joined adapter that is none: directories of its own, no kernel behind it. */
static char fuzz_dir[] = "/tmp/btshare-fuzz-XXXXXX";

static void fuzz_cleanup(void)
{
	char cmd[80];

	snprintf(cmd, sizeof(cmd), "rm -rf %s", fuzz_dir);
	if (system(cmd)) { /* it stays */ }
}

static inline void fuzz_adapter(struct bts *b)
{
	memset(b, 0, sizeof(*b));
	b->mgmt = b->member = b->timer = b->watch = b->interval = -1;
	b->index = -1;
	strcpy(b->name, "fuzz");
	strcpy(b->addr_s, "AA:BB:CC:DD:EE:FF");
	b->ep = epoll_create1(EPOLL_CLOEXEC);
	if (!mkdtemp(fuzz_dir) || bts_dirs(b, fuzz_dir, -1) < 0 || b->ep < 0)
		abort();
	snprintf(b->key_dir, sizeof(b->key_dir), "%s", fuzz_dir);
	atexit(fuzz_cleanup);
}
#endif
