// SPDX-License-Identifier: BSD-2-Clause
/*
 * The kernel's Bluetooth management socket. Any number of programs can have one open, and each
 * gets every event: this is what makes sharing an adapter possible at all.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "internal.h"

#define CMD_MS	5000

static _Thread_local char why[200];

void bts_fail(int err, const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(why, sizeof(why), fmt, ap);
	va_end(ap);
	errno = err;
}

const char *bts_why(void)
{
	return why;
}

int bts_mgmt_open(void)
{
	struct sockaddr_hci a = { .hci_family = AF_BLUETOOTH, .hci_dev = HCI_DEV_NONE, .hci_channel = HCI_CHANNEL_CONTROL };
	int fd = socket(AF_BLUETOOTH, SOCK_RAW | SOCK_CLOEXEC | SOCK_NONBLOCK, BTPROTO_HCI);

	if (fd < 0) {
		bts_fail(errno == EAFNOSUPPORT ? ENODEV : errno, "no Bluetooth in this kernel, or no access to it");
		return -1;
	}
	if (bind(fd, (struct sockaddr *)&a, sizeof(a)) < 0) {
		int e = errno;

		close(fd);
		bts_fail(e, "the kernel's Bluetooth management socket: %s", strerror(e));
		return -1;
	}
	return fd;
}

/* Milliseconds since the machine started. 64 bits: 32 would be full after 24 days, also where long is 32. */
int64_t bts_now_ms(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

/* One packet from the socket: -1 on failure, 0 when there is none, else its length. */
static ssize_t packet(struct bts *b, uint8_t *buf, size_t max)
{
	ssize_t n = read(b->mgmt, buf, max);

	if (n < 0)
		return errno == EAGAIN || errno == EINTR ? 0 : -1;
	return n < 6 ? -1 : n;
}

/*
 * A command for adapter INDEX, and its answer: the kernel's status (0: done), or -1 when the
 * kernel did not answer. Up to RSP_MAX bytes of what it returned go to RSP. Events that arrive
 * meanwhile are handled as in bts_mgmt_read().
 */
int bts_mgmt_cmd(struct bts *b, unsigned index, unsigned op, const void *data, size_t len,
		 void *rsp, size_t rsp_max, size_t *rsp_len)
{
	uint8_t hdr[6] = { (uint8_t)op, (uint8_t)(op >> 8), (uint8_t)index, (uint8_t)(index >> 8),
			   (uint8_t)len, (uint8_t)(len >> 8) };
	struct iovec iov[2] = { { hdr, 6 }, { (void *)data, len } };
	struct msghdr m = { .msg_iov = iov, .msg_iovlen = len ? 2 : 1 };
	struct pollfd p = { .fd = b->mgmt, .events = POLLIN };
	uint8_t ev[2048];
	int64_t end = bts_now_ms() + CMD_MS, left;
	ssize_t n;

	if (rsp_len)
		*rsp_len = 0;
	if (sendmsg(b->mgmt, &m, 0) < 0)
		return -1;
	while ((left = end - bts_now_ms()) > 0) {
		if (poll(&p, 1, (int)left) <= 0)
			continue;
		n = packet(b, ev, sizeof(ev));
		if (n < 0)
			return -1;
		if (n == 0)
			continue;
		unsigned code = ev[0] | ev[1] << 8, idx = ev[2] | ev[3] << 8;

		if ((code == EV_CMD_COMPLETE || code == EV_CMD_STATUS) && n >= 9 &&
		    (ev[6] | ev[7] << 8) == (int)op && idx == index) {
			size_t got = (size_t)n - 9;

			if (rsp && got) {
				if (got > rsp_max)
					got = rsp_max;
				memcpy(rsp, ev + 9, got);
				if (rsp_len)
					*rsp_len = got;
			}
			return ev[8];
		}
		bts_mgmt_event(b, code, idx, ev + 6, (size_t)n - 6);
	}
	errno = ETIMEDOUT;
	return -1;
}

/* One event from the socket, handled: 1; 0 when there is none; -1 when the socket has failed. */
int bts_mgmt_read_one(struct bts *b)
{
	uint8_t ev[2048];
	ssize_t n = packet(b, ev, sizeof(ev));

	if (n > 0)
		bts_mgmt_event(b, ev[0] | ev[1] << 8, ev[2] | ev[3] << 8, ev + 6, (size_t)n - 6);
	return n > 0 ? 1 : (int)n;
}
