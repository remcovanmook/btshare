// SPDX-License-Identifier: BSD-2-Clause
/*
 * Claims: a file that says "this is mine", for as long as its owner runs.
 *
 * The owner keeps the file locked (flock). The kernel lets go of the lock when the owner exits,
 * also when it crashes, so a claim file that can be locked belongs to a program that has gone.
 *
 * A claim is made in three steps, so that no other program ever sees the file without its lock:
 * a file of another name is made and locked, then given the claim's name with link(), which
 * fails when the name is taken, and then the first name is removed.
 *
 * The lock is on the open file. A child made with fork() has the file open too and keeps the
 * claim alive: a program that forks closes the claims in the child, or execs (they are
 * close-on-exec).
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include "internal.h"

/*
 * If the claim at PATH belongs to a program that has gone: its file, locked, for the caller to
 * clean up what the claim stood for and then bts_claim_bury(). -1 with EBUSY if its owner is
 * alive, with ENOENT if there is no such claim.
 */
int bts_claim_dead(const char *path)
{
	struct stat a, c;
	int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);	/* a link is no claim */

	if (fd < 0)
		return -1;
	if (flock(fd, LOCK_EX | LOCK_NB) < 0) {
		close(fd);
		errno = EBUSY;
		return -1;
	}
	/* it may have been buried, and made again by a new owner, since the open() */
	if (fstat(fd, &a) < 0 || lstat(path, &c) < 0 || a.st_ino != c.st_ino || a.st_dev != c.st_dev) {
		close(fd);
		errno = ENOENT;
		return -1;
	}
	return fd;
}

void bts_claim_bury(const char *path, int fd)
{
	unlink(path);
	close(fd);
}

/* For a status tool: 1 if the claim's owner runs, 0 if it has gone. Nothing is removed. */
int bts_claim_alive(const char *path)
{
	int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC), alive;

	if (fd < 0)
		return 0;
	alive = flock(fd, LOCK_EX | LOCK_NB) < 0;
	close(fd);
	return alive;
}

/*
 * Claim NAME in DIR for OWNER (written into the file, for people and tools). The file, to keep
 * open for as long as the claim holds, or -1: EEXIST when a running program has it.
 */
int bts_claim(const char *dir, const char *name, const char *owner)
{
	char line[80];
	int n = snprintf(line, sizeof(line), "%s\n", owner);

	return bts_claim_data(dir, name, line, n < (int)sizeof(line) ? (size_t)n : sizeof(line) - 1);
}

/* The same, with LEN bytes of DATA as the file's content. */
int bts_claim_data(const char *dir, const char *name, const void *data, size_t len)
{
	char path[PATH_LEN], tmp[PATH_LEN];
	int fd, dead, tries;

	if (snprintf(path, sizeof(path), "%s/%s", dir, name) >= (int)sizeof(path) ||
	    snprintf(tmp, sizeof(tmp), "%s/.%s.%ld", dir, name, (long)getpid()) >= (int)sizeof(tmp)) {
		errno = ENAMETOOLONG;
		return -1;
	}
	for (tries = 0; tries < 3; tries++) {
		unlink(tmp);	/* ours, from an earlier life with the same pid */
		fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
		if (fd < 0)
			return -1;
		if (flock(fd, LOCK_EX | LOCK_NB) < 0 || write(fd, data, len) != (ssize_t)len) {
			int e = errno;

			unlink(tmp);
			close(fd);
			errno = e;
			return -1;
		}
		if (link(tmp, path) == 0) {
			unlink(tmp);
			return fd;
		}
		unlink(tmp);
		close(fd);
		if (errno != EEXIST)
			return -1;
		dead = bts_claim_dead(path);
		if (dead < 0 && errno == EBUSY) {
			errno = EEXIST;
			return -1;
		}
		if (dead >= 0)
			bts_claim_bury(path, dead);
		/* gone now, one way or the other: again */
	}
	errno = EEXIST;
	return -1;
}

void bts_release(const char *dir, const char *name, int fd)
{
	char path[PATH_LEN];

	if (fd < 0)
		return;
	if (snprintf(path, sizeof(path), "%s/%s", dir, name) < (int)sizeof(path))
		unlink(path);
	close(fd);
}
