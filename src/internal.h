/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef BTSHARE_INTERNAL_H
#define BTSHARE_INTERNAL_H

#include <stddef.h>
#include <stdint.h>
#include <sys/socket.h>

#include "btshare.h"

/* The kernel's Bluetooth socket ABI (include/net/bluetooth/): no libbluetooth needed. */
#ifndef AF_BLUETOOTH
#define AF_BLUETOOTH		31
#endif
#define BTPROTO_HCI		1
#define HCI_DEV_NONE		0xffff
#define HCI_CHANNEL_CONTROL	3	/* the management API */

struct sockaddr_hci {
	sa_family_t hci_family;
	unsigned short hci_dev;
	unsigned short hci_channel;
};

#define BDADDR_BREDR		0
#define BDADDR_LE_PUBLIC	1
#define BDADDR_LE_RANDOM	2

/* Management commands, events and settings (doc/mgmt-api.txt in BlueZ). */
#define OP_READ_INDEX_LIST	0x0003
#define OP_READ_INFO		0x0004
#define OP_SET_POWERED		0x0005
#define OP_SET_SSP		0x000b
#define OP_SET_LE		0x000d
#define OP_LOAD_LINK_KEYS	0x0012
#define OP_LOAD_LTKS		0x0013
#define OP_SET_SC		0x002d
#define OP_LOAD_IRKS		0x0030
#define OP_REMOVE_ADVERTISING	0x003f
#define OP_REMOVE_ADV_MONITOR	0x0053

#define EV_CMD_COMPLETE		0x0001
#define EV_CMD_STATUS		0x0002
#define EV_INDEX_ADDED		0x0004
#define EV_INDEX_REMOVED	0x0005
#define EV_NEW_SETTINGS		0x0006

#define SET_POWERED		(1u << 0)
#define SET_SSP			(1u << 6)
#define SET_LE			(1u << 9)
#define SET_SC			(1u << 11)

#define ST_INVALID_INDEX	0x11
#define ST_PERMISSION_DENIED	0x14

#define NAME_MAX_LEN		32
#define DIR_LEN			160
#define PATH_LEN		512

struct bts {
	const struct bts_events *events;
	void *user;
	char name[NAME_MAX_LEN + 1];
	char run[DIR_LEN];	/* <run_dir>/<adapter address> */
	char key_dir[DIR_LEN];
	int mgmt, ep;
	int index;		/* -1 while the adapter is gone */
	uint8_t addr[6];	/* least significant byte first, as the kernel has it */
	char addr_s[18];
	uint32_t settings;
	int n_keys;
	int member;		/* the claim that says this program has joined */
	unsigned pending;	/* events for the program, delivered by bts_dispatch(): 1 << state */
	uint16_t added[8];	/* adapters that appeared while ours was gone, to look at */
	int n_added;
};

/* why.c */
void bts_fail(int err, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

/* claim.c */
int bts_claim(const char *dir, const char *name, const char *owner);
void bts_release(const char *dir, const char *name, int fd);
int bts_claim_dead(const char *path);
void bts_claim_bury(const char *path, int fd);
int bts_claim_alive(const char *path);

/* mgmt.c */
int bts_mgmt_open(void);
int bts_mgmt_cmd(struct bts *b, unsigned index, unsigned op, const void *data, size_t len,
		 void *rsp, size_t rsp_max, size_t *rsp_len);
int bts_mgmt_read(struct bts *b);
void bts_mgmt_event(struct bts *b, unsigned ev, unsigned index, const uint8_t *p, size_t n);

/* keys.c */
int bts_keys_load(struct bts *b);
int bts_keys_count(const char *key_dir, const char *bluez_dir, const char *adapter, int counts[4]);

/* addr.c */
void bts_addr_str(char out[18], const uint8_t addr[6]);
int bts_addr_parse(const char *s, uint8_t addr[6]);
int bts_hex(char c);

/* join.c */
int bts_setup(struct bts *b);
void bts_sweep(struct bts *b);

#endif
