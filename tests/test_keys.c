// SPDX-License-Identifier: BSD-2-Clause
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
	CHECK("no directory: no keys", bts_keys_count(NULL, ours, theirs, "AA:AA:AA:AA:AA:AA", n) == 0 && n[0] == 0);
	put(ours, "11:11:11:11:11:11", both);
	bts_keys_count(NULL, ours, theirs, "AA:AA:AA:AA:AA:AA", n);
	CHECK("a device with every key: 1 link key, 2 long-term keys, 1 identity key", n[0] == 1 && n[1] == 1 && n[2] == 2 && n[3] == 1);
	put(ours, "22:22:22:22:22:22", le_old);
	put(ours, "33:33:33:33:33:33", none);
	put(ours, "44:44:44:44:44:44", bad);
	put(ours, "not-a-device-dir!", both);
	bts_keys_count(NULL, ours, theirs, "AA:AA:AA:AA:AA:AA", n);
	CHECK("the old name of a key is read; files without keys count for nothing", n[0] == 2 && n[1] == 1 && n[2] == 3 && n[3] == 1);
	put(theirs, "11:11:11:11:11:11", le_old);
	put(theirs, "55:55:55:55:55:55", le_old);
	bts_keys_count(NULL, ours, theirs, "AA:AA:AA:AA:AA:AA", n);
	CHECK("bluetoothd's directory adds its devices, but not one we have", n[0] == 3 && n[1] == 1 && n[2] == 4 && n[3] == 1);
	bts_keys_count(NULL, ours, theirs, "BB:BB:BB:BB:BB:BB", n);
	CHECK("another adapter has none of them", n[0] == 0);
	/* what keys a device has */
	{
		unsigned k;

		bts_bluez_keys = theirs;
		k = bts_keys_of("/tmp/btshare-no-run/x", ours, "AA:AA:AA:AA:AA:AA", "11:11:11:11:11:11");
		CHECK("a device's keys: classic with Secure Connections and authenticated (type 8), 16 bytes",
		      (k & 0xffff) == (BTS_KEY_PRESENT | BTS_KEY_AUTH | BTS_KEY_SC | 16u << 8));
		CHECK("and LE, not authenticated, 16 bytes", k >> 16 == (BTS_KEY_PRESENT | 16u << 8));
		k = bts_keys_of("/tmp/btshare-no-run/x", ours, "AA:AA:AA:AA:AA:AA", "22:22:22:22:22:22");
		CHECK("a device with only an LE key, authenticated", k == (BTS_KEY_PRESENT | BTS_KEY_AUTH | 16u << 8) << 16);
		CHECK("a device only bluetoothd knows", bts_keys_of("/tmp/btshare-no-run/x", ours, "AA:AA:AA:AA:AA:AA", "55:55:55:55:55:55") >> 16 & BTS_KEY_PRESENT);
		CHECK("a device without keys, and one that is not there", !bts_keys_of("/tmp/btshare-no-run/x", ours, "AA:AA:AA:AA:AA:AA", "33:33:33:33:33:33") &&
		      !bts_keys_of("/tmp/btshare-no-run/x", ours, "AA:AA:AA:AA:AA:AA", "99:99:99:99:99:99"));
	}
	/* storing a pairing keeps what the device had for the other kind of link */
	{
		struct bts_newkeys nk;
		unsigned k;
		char run[] = "/tmp/btshare-run-XXXXXX";

		if (!mkdtemp(run))
			return 1;
		memset(&nk, 0, sizeof(nk));
		memcpy(nk.peer, "\x22\x22\x22\x22\x22\x22\x00", 7);
		nk.has_lk = 1;
		memcpy(nk.lk.addr, nk.peer, 7);
		nk.lk.type = 7;
		CHECK("a classic key is stored for a device that had an LE key", bts_keys_store(run, ours, "AA:AA:AA:AA:AA:AA", &nk) == 0);
		snprintf(cmd, sizeof(cmd), "%s/AA:AA:AA:AA:AA:AA/22:22:22:22:22:22/info.new", ours);
		CHECK("written under another name first, which is gone", access(cmd, F_OK) < 0);
		{
			char *slash = strrchr(run, '/');

			snprintf(cmd, sizeof(cmd), "%s/keys.lock", run);
			CHECK("the lock is not in the adapter's directory, where the group writes", access(cmd, F_OK) < 0);
			snprintf(cmd, sizeof(cmd), "%.*s/.%s.keys.lock", (int)(slash - run), run, slash + 1);
			CHECK("but beside it", access(cmd, F_OK) == 0);
			unlink(cmd);
		}
		k = bts_keys_of("/tmp/btshare-no-run/x", ours, "AA:AA:AA:AA:AA:AA", "22:22:22:22:22:22");
		CHECK("it has both now: the LE key was kept", (k & BTS_KEY_PRESENT) && (k & BTS_KEY_SC) && (k >> 16 & BTS_KEY_PRESENT) && (k >> 16 & BTS_KEY_AUTH));
		memcpy(nk.peer, "\x55\x55\x55\x55\x55\x55\x00", 7);
		memcpy(nk.lk.addr, nk.peer, 7);
		bts_keys_store(run, ours, "AA:AA:AA:AA:AA:AA", &nk);
		k = bts_keys_of("/tmp/btshare-no-run/x", ours, "AA:AA:AA:AA:AA:AA", "55:55:55:55:55:55");
		CHECK("a device whose LE key was bluetoothd's keeps it in our file", (k & BTS_KEY_PRESENT) && (k >> 16 & BTS_KEY_PRESENT));
		memset(&nk, 0, sizeof(nk));
		memcpy(nk.peer, "\x22\x22\x22\x22\x22\x22\x02", 7);
		nk.n_ltk = 1;
		memcpy(nk.ltk[0].addr, nk.peer, 7);
		nk.ltk[0].type = 2;
		nk.ltk[0].enc_size = 16;
		bts_keys_store(run, ours, "AA:AA:AA:AA:AA:AA", &nk);
		k = bts_keys_of("/tmp/btshare-no-run/x", ours, "AA:AA:AA:AA:AA:AA", "22:22:22:22:22:22");
		CHECK("a new LE key replaces the LE key and keeps the classic one", (k & BTS_KEY_PRESENT) && (k >> 16 & BTS_KEY_SC) && !(k >> 16 & BTS_KEY_AUTH));

		/* forgetting: our file, and the keys in bluetoothd's */
		CHECK("forget a device in both directories", bts_keys_forget(run, ours, "AA:AA:AA:AA:AA:AA", "11:11:11:11:11:11") == 0);
		CHECK("it has no keys left in either", !bts_keys_of("/tmp/btshare-no-run/x", ours, "AA:AA:AA:AA:AA:AA", "11:11:11:11:11:11"));
		put(theirs, "66:66:66:66:66:66", both);
		bts_keys_forget(run, ours, "AA:AA:AA:AA:AA:AA", "66:66:66:66:66:66");
		{
			char path[400], text[600] = "";
			FILE *f;

			snprintf(path, sizeof(path), "%s/AA:AA:AA:AA:AA:AA/66:66:66:66:66:66/info", theirs);
			f = fopen(path, "r");
			if (f) {
				text[fread(text, 1, sizeof(text) - 1, f)] = 0;
				fclose(f);
			}
			CHECK("bluetoothd's file keeps what is not a key", !strcmp(text, "[General]\nName=box\nAddressType=public\n"));
		}
		bts_keys_count(NULL, ours, theirs, "AA:AA:AA:AA:AA:AA", n);
		CHECK("and the device is not loaded any more", !bts_keys_of("/tmp/btshare-no-run/x", ours, "AA:AA:AA:AA:AA:AA", "66:66:66:66:66:66"));
		CHECK("forgetting a device that is not there is no failure", bts_keys_forget(run, ours, "AA:AA:AA:AA:AA:AA", "99:99:99:99:99:99") == 0);
		snprintf(cmd, sizeof(cmd), "rm -rf %s", run);
		if (system(cmd))
			return 1;
	}
	/* bluetoothd's files have more than keys, and the keys may come after it */
	{
		static char big[20000];
		size_t fill;
		int at;

		for (fill = 6000; fill <= 17000; fill += 11000) {
			at = sprintf(big, "[General]\nName=");
			memset(big + at, 'x', fill);
			strcpy(big + at + fill, "\n\n[LinkKey]\nKey=" KEY "\nType=4\nPINLength=0\n");
			put(ours, fill == 6000 ? "77:77:77:77:77:77" : "88:88:88:88:88:88", big);
		}
		CHECK("a key 6000 bytes into a file is found", bts_keys_of("/tmp/btshare-no-run/x", ours, "AA:AA:AA:AA:AA:AA", "77:77:77:77:77:77") & BTS_KEY_PRESENT);
		CHECK("a file larger than a device's file is, is not read in part", !bts_keys_of("/tmp/btshare-no-run/x", ours, "AA:AA:AA:AA:AA:AA", "88:88:88:88:88:88"));
	}
	snprintf(cmd, sizeof(cmd), "rm -rf %s %s", ours, theirs);
	if (system(cmd))
		return 1;
	return failed;
}
