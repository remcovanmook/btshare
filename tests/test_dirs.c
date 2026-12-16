// SPDX-License-Identifier: BSD-2-Clause
/*
 * An adapter's directories: made once, and a link in a directory's place is not followed. As root
 * (the helper's case) also who owns them, and that nothing outside them is changed. Needs no
 * Bluetooth.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "../src/internal.h"

#define ADDR "AA:BB:CC:DD:EE:FF"

static int failed;
#define CHECK(what, cond) do { if (!(cond)) { printf("FAIL: %s\n", what); failed = 1; } else printf("ok: %s\n", what); } while (0)

static unsigned mode_of(const char *path)
{
	struct stat st;

	return lstat(path, &st) < 0 ? 0 : (unsigned)st.st_mode & 07777;
}

int main(void)
{
	char dir[] = "/tmp/btshare-dirs-XXXXXX", run[100], adapter[150], member[200], outside[100], aside[150], cmd[300];
	struct bts b;
	struct stat st;
	int r;

	memset(&b, 0, sizeof(b));
	strcpy(b.addr_s, ADDR);
	if (!mkdtemp(dir))
		return 1;
	snprintf(run, sizeof(run), "%s/run", dir);
	snprintf(adapter, sizeof(adapter), "%s/" ADDR, run);
	snprintf(member, sizeof(member), "%s/member", adapter);
	snprintf(outside, sizeof(outside), "%s/outside", dir);
	snprintf(aside, sizeof(aside), "%s/aside", run);
	if (mkdir(outside, 0700) < 0)
		return 1;

	CHECK("the directories are made", bts_dirs(&b, run, -1) == 0 && mode_of(member) == 0755 && !strcmp(b.run, adapter));
	CHECK("and are there the next time", bts_dirs(&b, run, -1) == 0);

	if (rmdir(member) < 0 || symlink(outside, member) < 0)
		return 1;
	r = bts_dirs(&b, run, -1);
	CHECK("a link where a directory of the adapter was: refused", r < 0 && errno == ENOTDIR);
	if (unlink(member) < 0 || rename(adapter, aside) < 0 || symlink(outside, adapter) < 0)
		return 1;
	r = bts_dirs(&b, run, -1);
	CHECK("a link where the adapter's directory was: refused", r < 0 && errno == ENOTDIR);
	snprintf(cmd, sizeof(cmd), "%s/member", outside);
	CHECK("and nothing is made behind it", access(cmd, F_OK) < 0 && mode_of(outside) == 0700);

	if (geteuid() == 0) {	/* as the helper: for a group */
		gid_t group = 54321;

		if (unlink(adapter) < 0 || chmod(run, 02777) < 0 || chown(run, 12345, group) < 0)
			return 1;
		CHECK("for a group: made", bts_dirs(&b, run, (long)group) == 0);
		CHECK("the directory above the adapters is root's alone, also when it was not",
		      stat(run, &st) == 0 && st.st_uid == 0 && st.st_gid == 0 && (st.st_mode & 07777) == 0755);
		CHECK("the adapter's directories are the group's to write in",
		      stat(member, &st) == 0 && st.st_gid == group && (st.st_mode & 07777) == 02775 &&
		      stat(adapter, &st) == 0 && st.st_gid == group && (st.st_mode & 07777) == 02775);
		if (rmdir(member) < 0 || symlink(outside, member) < 0)
			return 1;
		r = bts_dirs(&b, run, (long)group);
		CHECK("a link in a directory's place is refused, and what it points to is not changed",
		      r < 0 && stat(outside, &st) == 0 && st.st_gid != group && (st.st_mode & 07777) == 0700);
		strcat(aside, "2");
		if (unlink(member) < 0 || rename(adapter, aside) < 0 || symlink(outside, adapter) < 0)
			return 1;
		r = bts_dirs(&b, run, (long)group);
		CHECK("the same for the adapter's directory",
		      r < 0 && stat(outside, &st) == 0 && st.st_gid != group && (st.st_mode & 07777) == 0700);
	} else
		printf("skipped: the helper's case, which needs root\n");

	snprintf(cmd, sizeof(cmd), "rm -rf %s", dir);
	if (system(cmd))
		return 1;
	return failed;
}
