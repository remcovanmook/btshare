// SPDX-License-Identifier: BSD-2-Clause
/* Claims: made once, gone with their owner, cleaned up by the next. Needs no Bluetooth. */
#define _GNU_SOURCE
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "../src/internal.h"

static int failed;
#define CHECK(what, cond) do { if (!(cond)) { printf("FAIL: %s\n", what); failed = 1; } else printf("ok: %s\n", what); } while (0)

int main(void)
{
	char dir[] = "/tmp/btshare-test-XXXXXX", path[300];
	int a, b, fd, pfd[2];
	pid_t pid;
	char c;

	if (!mkdtemp(dir))
		return 1;
	snprintf(path, sizeof(path), "%s/slot", dir);

	a = bts_claim(dir, "slot", "one");
	CHECK("a claim is made", a >= 0 && access(path, F_OK) == 0);
	b = bts_claim(dir, "slot", "two");
	CHECK("a second claim on it fails with EEXIST", b < 0 && errno == EEXIST);
	CHECK("its owner counts as alive", bts_claim_alive(path) == 1);
	fd = bts_claim_dead(path);
	CHECK("it is not taken for dead", fd < 0 && errno == EBUSY);
	bts_release(dir, "slot", a);
	CHECK("a release removes the file", access(path, F_OK) < 0);

	/* a link with a claim's name, to a file elsewhere: that file is not opened or locked */
	if (symlink("/etc/passwd", path) < 0)
		return 1;
	fd = bts_claim_dead(path);
	CHECK("a link is no claim: not dead, not alive", fd < 0 && errno != EBUSY && bts_claim_alive(path) == 0);
	unlink(path);

	/* a named pipe with a claim's name: nobody waits for it to be written to, and it is cleaned up as a dead claim */
	if (mkfifo(path, 0644) < 0)
		return 1;
	CHECK("a named pipe is not waited for: no claim that lives", bts_claim_alive(path) == 0);
	a = bts_claim(dir, "slot", "one");
	CHECK("and the name can be claimed over it", a >= 0);
	bts_release(dir, "slot", a);

	/* an owner that is killed: its claim stays as a file, and the next program takes it over */
	if (pipe(pfd) < 0)
		return 1;
	pid = fork();
	if (pid == 0) {
		close(pfd[0]);
		if (bts_claim(dir, "slot", "child") < 0)
			_exit(1);
		if (write(pfd[1], "r", 1) != 1)
			_exit(1);
		pause();
		_exit(0);
	}
	close(pfd[1]);
	if (read(pfd[0], &c, 1) != 1)
		return 1;
	b = bts_claim(dir, "slot", "two");
	CHECK("another process's claim holds", b < 0 && errno == EEXIST);
	kill(pid, SIGKILL);
	waitpid(pid, NULL, 0);
	CHECK("the killed owner's file is still there", access(path, F_OK) == 0);
	CHECK("its owner counts as gone", bts_claim_alive(path) == 0);
	fd = bts_claim_dead(path);
	CHECK("it is found dead, and kept for cleaning up", fd >= 0 && access(path, F_OK) == 0);
	b = bts_claim(dir, "slot", "two");
	CHECK("nobody else takes it meanwhile", b < 0 && errno == EEXIST);
	bts_claim_bury(path, fd);
	CHECK("buried", access(path, F_OK) < 0);

	pid = fork();
	if (pid == 0) {
		if (bts_claim(dir, "slot", "child") < 0)
			_exit(1);
		_exit(0);	/* without a release */
	}
	waitpid(pid, NULL, 0);
	b = bts_claim(dir, "slot", "two");
	CHECK("a claim over a dead one succeeds", b >= 0);
	bts_release(dir, "slot", b);
	rmdir(dir);
	return failed;
}
