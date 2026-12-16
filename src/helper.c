// SPDX-License-Identifier: BSD-2-Clause
/*
 * Joining without being root.
 *
 * The kernel asks for CAP_NET_ADMIN for everything that changes an adapter through the
 * management socket, and that capability covers the whole network, not Bluetooth. But it asks
 * when the socket is opened, and the socket keeps what it was given. So a small program that may
 * do this, btshare-helper (tools/helper.c), opens the socket and passes it to the program that
 * ran it. Who may run the helper is who may use Bluetooth: it is installed for a group.
 *
 * The helper also loads the keys, so that the programs of that group never read the key files.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include "internal.h"

/* Pass FD over the socket TO, with a number beside it. */
int bts_send_fd(int to, int fd, int count)
{
	union { struct cmsghdr h; char buf[CMSG_SPACE(sizeof(int))]; } c;
	struct iovec iov = { &count, sizeof(count) };
	struct msghdr m = { .msg_iov = &iov, .msg_iovlen = 1, .msg_control = c.buf, .msg_controllen = sizeof(c.buf) };

	memset(&c, 0, sizeof(c));
	c.h.cmsg_level = SOL_SOCKET;
	c.h.cmsg_type = SCM_RIGHTS;
	c.h.cmsg_len = CMSG_LEN(sizeof(int));
	memcpy(CMSG_DATA(&c.h), &fd, sizeof(int));
	return sendmsg(to, &m, 0) < 0 ? -1 : 0;
}

/*
 * Run the helper for ACTION ("join" or "watch") on adapter INDEX: the socket it passes, or -1
 * with bts_why(). COUNT gets the number it sent along (join: the devices with keys).
 */
int bts_helper(const char *action, int index, int *count)
{
	const char *path = getenv("BTSHARE_HELPER") ? getenv("BTSHARE_HELPER") : BTS_HELPER;
	union { struct cmsghdr h; char buf[CMSG_SPACE(sizeof(int))]; } c;
	int sv[2], status, n = 0, fd = -1;
	struct iovec iov = { &n, sizeof(n) };
	struct msghdr m = { .msg_iov = &iov, .msg_iovlen = 1, .msg_control = c.buf, .msg_controllen = sizeof(c.buf) };
	struct cmsghdr *h;
	char num[12];
	pid_t pid;

	if (access(path, X_OK) < 0) {
		bts_fail(EPERM, errno == ENOENT ? "this needs root: %s is not installed" :
			 "this needs root, or membership of the group that may run %s", path);
		return -1;
	}
	if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv) < 0)
		return -1;
	snprintf(num, sizeof(num), "%d", index);
	pid = fork();
	if (pid < 0) {
		close(sv[0]);
		close(sv[1]);
		return -1;
	}
	if (pid == 0) {
		if (sv[1] == 3)
			fcntl(3, F_SETFD, 0);
		else if (dup2(sv[1], 3) < 0)	/* dup2 clears close-on-exec */
			_exit(126);
		execl(path, "btshare-helper", action, num, (char *)NULL);
		_exit(127);
	}
	close(sv[1]);
	if (recvmsg(sv[0], &m, MSG_CMSG_CLOEXEC) == (ssize_t)sizeof(n)) {
		h = CMSG_FIRSTHDR(&m);	/* the helper sends one */
		if (h && h->cmsg_level == SOL_SOCKET && h->cmsg_type == SCM_RIGHTS && h->cmsg_len == CMSG_LEN(sizeof(int)))
			memcpy(&fd, CMSG_DATA(h), sizeof(int));
	}
	close(sv[0]);
	while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
		;
	if (fd < 0 && WIFEXITED(status) && WEXITSTATUS(status) == 3) {
		bts_fail(EADDRINUSE, "bluetoothd, or another program that does not share it, looks after adapter hci%d", index);
		return -1;
	}
	if (fd < 0) {
		bts_fail(!strcmp(action, "sdp") ? EADDRINUSE : EPERM, "%s did not pass a socket (is it installed setuid root, for your group?)", path);
		return -1;
	}
	if (count)
		*count = n;
	return fd;
}

/*
 * Run the helper for an ACTION that passes no socket: "store" (MSG: a struct bts_newkeys) or
 * "forget" (ARG: the device's address). 0, or -1 with bts_why().
 */
int bts_helper_msg(const char *action, int index, const char *arg, const void *msg, size_t len)
{
	int r = -1;

	if (bts_helper_ask(action, index, arg, msg, len, &r) < 0)
		r = -1;
	if (r != 0)
		bts_fail(EPERM, "%s could not %s", getenv("BTSHARE_HELPER") ? getenv("BTSHARE_HELPER") : BTS_HELPER,
			 !strcmp(action, "store") ? "store the keys" : "remove the keys");
	return r == 0 ? 0 : -1;
}

/* The same, for an action that answers with a number ("keys": what keys a device has). 0, or -1. */
int bts_helper_ask(const char *action, int index, const char *arg, const void *msg, size_t len, int *answer)
{
	const char *path = getenv("BTSHARE_HELPER") ? getenv("BTSHARE_HELPER") : BTS_HELPER;
	int sv[2], status, r = -1, got = 0;
	char num[12];
	pid_t pid;

	if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv) < 0)
		return -1;
	snprintf(num, sizeof(num), "%d", index);
	pid = fork();
	if (pid < 0) {
		close(sv[0]);
		close(sv[1]);
		return -1;
	}
	if (pid == 0) {
		if (sv[1] == 3)
			fcntl(3, F_SETFD, 0);
		else if (dup2(sv[1], 3) < 0)
			_exit(126);
		execl(path, "btshare-helper", action, num, arg, (char *)NULL);
		_exit(127);
	}
	close(sv[1]);
	if (!msg || send(sv[0], msg, len, MSG_NOSIGNAL) == (ssize_t)len)
		got = recv(sv[0], &r, sizeof(r), 0) == (ssize_t)sizeof(r);
	close(sv[0]);
	while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
		;
	*answer = r;
	return got ? 0 : -1;
}
