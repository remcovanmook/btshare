// SPDX-License-Identifier: GPL-2.0-or-later
/* Key files: read as bluetoothd writes them, from two directories. Needs no Bluetooth. The keys here are made up. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "../src/internal.h"

static int failed;
#define CHECK(what, cond) do { if (!(cond)) { printf("FAIL: %s\n", what); failed = 1; } else printf("ok: %s\n", what); } while (0)

#define KEY "000102030405060708090A0B0C0D0E0F"
static const char both[] = "[General]\nName=box\nAddressType=public\n\n[LinkKey]\nKey=" KEY "\nType=8\nPINLength=0\n\n"
	"[LongTermKey]\nKey=" KEY "\nAuthenticated=0\nEncSize=16\nEDiv=0\nRand=0\n\n"
	"[PeripheralLongTermKey]\nKey=" KEY "\nAuthenticated=0\nEncSize=16\nEDiv=0\nRand=0\n\n"
	"[SlaveLongTermKey]\nKey=" KEY "\nAuthenticated=0\nEncSize=16\nEDiv=0\nRand=0\n\n"
	"[IdentityResolvingKey]\nKey=" KEY "\n";
static const char le_old[] = "[General]\nAddressType=static\n\n[SlaveLongTermKey]\nKey=" KEY "\nAuthenticated=1\nEncSize=16\nEDiv=12\nRand=34\n";
static const char none[] = "[General]\nName=seen once\n";
static const char bad[] = "[LinkKey]\nKey=nothex\n";

static void put(const char *store, const char *device, const char *text)
{
	char path[400];
	FILE *f;

	snprintf(path, sizeof(path), "%s/AA:AA:AA:AA:AA:AA", store);
	mkdir(path, 0700);
	snprintf(path, sizeof(path), "%s/AA:AA:AA:AA:AA:AA/%s", store, device);
	mkdir(path, 0700);
	strcat(path, "/info");
	f = fopen(path, "w");
	fputs(text, f);
	fclose(f);
}

int main(void)
{
	char ours[] = "/tmp/btshare-keys-XXXXXX", theirs[] = "/tmp/btshare-bluez-XXXXXX", cmd[200];
	int n[4];

	if (!mkdtemp(ours) || !mkdtemp(theirs))
		return 1;
	CHECK("no directory: no keys", bts_keys_count(ours, theirs, "AA:AA:AA:AA:AA:AA", n) == 0 && n[0] == 0);
	put(ours, "11:11:11:11:11:11", both);
	bts_keys_count(ours, theirs, "AA:AA:AA:AA:AA:AA", n);
	CHECK("a device with every key: 1 link key, 2 long-term keys, 1 identity key", n[0] == 1 && n[1] == 1 && n[2] == 2 && n[3] == 1);
	put(ours, "22:22:22:22:22:22", le_old);
	put(ours, "33:33:33:33:33:33", none);
	put(ours, "44:44:44:44:44:44", bad);
	put(ours, "not-a-device-dir!", both);
	bts_keys_count(ours, theirs, "AA:AA:AA:AA:AA:AA", n);
	CHECK("the old name of a key is read; files without keys count for nothing", n[0] == 2 && n[1] == 1 && n[2] == 3 && n[3] == 1);
	put(theirs, "11:11:11:11:11:11", le_old);
	put(theirs, "55:55:55:55:55:55", le_old);
	bts_keys_count(ours, theirs, "AA:AA:AA:AA:AA:AA", n);
	CHECK("bluetoothd's directory adds its devices, but not one we have", n[0] == 3 && n[1] == 1 && n[2] == 4 && n[3] == 1);
	bts_keys_count(ours, theirs, "BB:BB:BB:BB:BB:BB", n);
	CHECK("another adapter has none of them", n[0] == 0);
	snprintf(cmd, sizeof(cmd), "rm -rf %s %s", ours, theirs);
	if (system(cmd))
		return 1;
	return failed;
}
