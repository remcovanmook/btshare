/* SPDX-License-Identifier: BSD-2-Clause */
#ifndef BTSHARE_INTERNAL_H
#define BTSHARE_INTERNAL_H

#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/socket.h>
#include <unistd.h>

#include "btshare.h"

/* The kernel's Bluetooth socket ABI (include/net/bluetooth/): no libbluetooth needed. */
#ifndef AF_BLUETOOTH
#define AF_BLUETOOTH		31
#endif
#define BTPROTO_L2CAP		0
#define BTPROTO_HCI		1
#define BTPROTO_RFCOMM		3
#define SOL_BLUETOOTH		274
#define BT_SECURITY		4
#define HCI_DEV_NONE		0xffff
#define HCI_CHANNEL_RAW		0
#define HCI_CHANNEL_CONTROL	3	/* the management API */
#define SOL_HCI			0
#define HCI_FILTER		2

struct hci_filter {
	uint32_t type_mask;
	uint32_t event_mask[2];
	uint16_t opcode;
};

struct sockaddr_hci {
	sa_family_t hci_family;
	unsigned short hci_dev;
	unsigned short hci_channel;
};

struct bt_security {
	uint8_t level;
	uint8_t key_size;
};

struct sockaddr_l2 {
	sa_family_t l2_family;
	unsigned short l2_psm;		/* little-endian */
	uint8_t l2_bdaddr[6];
	unsigned short l2_cid;		/* little-endian */
	uint8_t l2_bdaddr_type;
};

struct sockaddr_rc {
	sa_family_t rc_family;
	uint8_t rc_bdaddr[6];
	uint8_t rc_channel;
};

#define BDADDR_BREDR		0
#define BDADDR_LE_PUBLIC	1
#define BDADDR_LE_RANDOM	2

/* Management commands, events and settings (doc/mgmt-api.txt in BlueZ). */
#define OP_READ_INDEX_LIST	0x0003
#define OP_READ_INFO		0x0004
#define OP_SET_POWERED		0x0005
#define OP_SET_DISCOVERABLE	0x0006
#define OP_SET_CONNECTABLE	0x0007
#define OP_SET_BONDABLE		0x0009
#define OP_SET_SSP		0x000b
#define OP_SET_IO_CAPABILITY	0x0018
#define OP_PAIR_DEVICE		0x0019
#define OP_CANCEL_PAIR_DEVICE	0x001a
#define OP_UNPAIR_DEVICE	0x001b
#define OP_USER_CONFIRM_REPLY	0x001c
#define OP_USER_CONFIRM_NEG	0x001d
#define OP_SET_LE		0x000d
#define OP_LOAD_LINK_KEYS	0x0012
#define OP_DISCONNECT		0x0014
#define OP_GET_CONNECTIONS	0x0015
#define OP_SET_DEF_SYSTEM_CONFIG	0x004c
#define OP_LOAD_LTKS		0x0013
#define OP_SET_SC		0x002d
#define OP_LOAD_IRKS		0x0030
#define OP_READ_ADV_FEATURES	0x003d
#define OP_ADD_ADVERTISING	0x003e
#define OP_REMOVE_ADVERTISING	0x003f
#define OP_ADD_EXT_ADV_PARAMS	0x0054
#define OP_ADD_EXT_ADV_DATA	0x0055
#define OP_START_DISCOVERY	0x0023
#define OP_ADD_ADV_MONITOR	0x0052
#define OP_REMOVE_ADV_MONITOR	0x0053

#define EV_CMD_COMPLETE		0x0001
#define EV_CMD_STATUS		0x0002
#define EV_INDEX_ADDED		0x0004
#define EV_INDEX_REMOVED	0x0005
#define EV_NEW_SETTINGS		0x0006
#define EV_NEW_LINK_KEY		0x0009
#define EV_NEW_LTK		0x000a
#define EV_DEVICE_CONNECTED	0x000b
#define EV_USER_CONFIRM_REQUEST	0x000f
#define EV_AUTH_FAILED		0x0011
#define EV_NEW_IRK		0x0018
#define EV_DEVICE_DISCONNECTED	0x000c
#define EV_DEVICE_FOUND		0x0012
#define EV_DISCOVERING		0x0013
#define EV_ADV_MONITOR_FOUND	0x002f
#define EV_ADVERTISING_REMOVED	0x0024

#define SET_POWERED		(1u << 0)
#define SET_CONNECTABLE		(1u << 1)
#define SET_DISCOVERABLE	(1u << 3)
#define SET_BONDABLE		(1u << 4)
#define SET_BREDR		(1u << 7)
#define SET_SSP			(1u << 6)
#define SET_LE			(1u << 9)
#define SET_SC			(1u << 11)

#define ST_INVALID_INDEX	0x11
#define ST_PERMISSION_DENIED	0x14

#define RUN_DIR			"/run/btshare"
#define KEY_DIR			"/var/lib/btshare"
/*
 * Where the helper is. The Makefile says where it installs it; this is for a build that does not
 * go through the Makefile (Go, Rust), and is where "make install" puts it when nothing else is said.
 */
#ifndef BTS_HELPER
#define BTS_HELPER		"/usr/local/libexec/btshare-helper"
#endif

/* The kernel's key records (include/net/bluetooth/mgmt.h); addr: 6 bytes and the address type. */
struct link_key { uint8_t addr[7], type, val[16], pin_len; } __attribute__((packed));
struct ltk { uint8_t addr[7], type, central, enc_size; uint16_t ediv; uint64_t rand; uint8_t val[16]; } __attribute__((packed));
struct irk { uint8_t addr[7], val[16]; } __attribute__((packed));

/* The keys of one pairing, as the kernel announced them. */
struct bts_newkeys {
	uint8_t peer[7];	/* the device, as it was addressed */
	uint8_t has_lk, n_ltk, has_irk;
	struct link_key lk;
	struct ltk ltk[2];
	struct irk irk;
} __attribute__((packed));

#define NAME_MAX_LEN		32
#define DIR_LEN			160
#define PATH_LEN		512
/*
 * How a file in an adapter's directories is opened for reading. Every program of the group
 * writes there, so a name may be anything: a link is not followed (it would be read, or locked,
 * as root), and a named pipe does not make the open wait for somebody to write to it.
 */
#define CLAIM_OPEN		(O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC)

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
	struct { uint8_t addr[7]; uint8_t up; } links[8];	/* devices that came or went, for bts_dispatch() to tell */
	int n_links;
	uint16_t added[8];	/* adapters that appeared while ours was gone, to look at */
	int n_added;
	struct bts_item *items;
	int timer;		/* a timerfd: the next time an item wants attention */
	int watch;		/* a raw HCI socket: the adapter's answers about advertising (advert.c) */
	int adv_cmd, adv_slot, adv_enable;	/* the advertising command last sent to the adapter */
	int keys_loaded;
	struct bts_report *reports;	/* a queue: REPORTS_MAX of them */
	int n_reports;
	unsigned report_seq;	/* counts the reports given out: an item gets each once */
	unsigned generation;	/* counts the changes to the list of items */
	int discovering;	/* a round of asking is under way, ours or another program's */
	int64_t discover_due;	/* when to try a round again */
	struct bts_pair *pair;		/* pairing.c */
	struct bts_sdp *sdp;		/* sdp.c */
	struct bts_gattd *gatt;		/* gatt.c */
	struct bts_gattc *clients;	/* gattc.c */
	struct bts_attempt *attempts;	/* connections being made (channel.c) */
	struct bts_use *uses;	/* devices this program has a channel to (join.c) */
	unsigned use_seq;
	int64_t use_look;	/* when to look again for channels the program closed itself; 0: there are none to look at */
	int interval;		/* the claim of the LE interval this program wants; -1: none */
	int interval_set;	/* the adapter's interval was set from here */
	int set_connectable;	/* "connectable" was switched on here: again when the adapter comes back */
	struct bts_given *given;	/* keys that this program gave devices for as long as it runs (keys.c) */
	int helped;		/* not root: the privileged sockets and the keys come from the helper (helper.c) */
};

struct bts_item {
	struct bts *b;
	struct bts_item *next;
	enum bts_kind kind;
	void (*notice)(struct bts_item *item, enum bts_item_state state, void *user);
	void *user;
	enum bts_item_state state, told;
	/* an advertisement */
	int slot, claim;
	uint8_t data[31], scan_rsp[31];
	unsigned data_len, scan_rsp_len, min_ms, max_ms;
	uint32_t flags;
	int asked, tries, again;	/* waiting for the adapter's answer; refusals in a row; add it again */
	int64_t due;		/* when to look at it again, 0: no need */
	/* a pairing window */
	int64_t until;
	int (*allow)(struct bts_item *item, const struct bts_peer *peer, void *user);
	void (*paired)(struct bts_item *item, const struct bts_peer *peer, int ok, void *user);
	int discoverable;
	int (*store)(struct bts_item *item, const struct bts_new_key *key, void *user);
	/* a GATT service */
	unsigned gatt_seq;
	int (*g_read)(struct bts_item *item, unsigned chrc, const struct bts_peer *peer, unsigned char *out, void *user);
	int (*g_write)(struct bts_item *item, unsigned chrc, const struct bts_peer *peer, const unsigned char *data, unsigned len, void *user);
	void (*g_subscribed)(struct bts_item *item, unsigned chrc, const struct bts_peer *peer, int on, void *user);
	/* a listener */
	char record[48];	/* its record's file in sdp/, if it is a service */
	int fd;
	enum bts_transport transport;
	unsigned number;
	void (*accepted)(struct bts_item *item, int fd, const struct bts_peer *peer, void *user);
	/* a scan */
	int active, monitor;	/* the kernel's handle of its scan filter, 0: none */
	uint8_t ad_type, value[31];
	unsigned value_len, repeat_ms;
	void (*found)(struct bts_item *item, const struct bts_found *device, void *user);
	unsigned report_gen;
	struct {
		uint8_t addr[7];
		uint32_t hash[2];	/* of the two forms of its data last reported */
		int64_t at;	/* 0: free */
	} seen[32];
};

/* A device that was heard, waiting for bts_dispatch() to give it to the scans. */
struct bts_report {
	uint8_t addr[7];
	int8_t rssi;
	uint32_t flags;
	uint16_t len;
	uint8_t data[255];
};

/* why.c */
void bts_fail(int err, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

/* claim.c */
int bts_claim(const char *dir, const char *name, const char *owner);
int bts_claim_data(const char *dir, const char *name, const void *data, size_t len);
void bts_release(const char *dir, const char *name, int fd);
int bts_claim_dead(const char *path);
void bts_claim_bury(const char *path, int fd);
int bts_claim_alive(const char *path);

/* advert.c */
#ifndef BTS_NO_ADVERT
struct bts_item *bts_advert_add(struct bts *b, const struct bts_advert *a);
void bts_advert_remove(struct bts_item *item);
void bts_advert_event(struct bts *b, unsigned ev, const uint8_t *p, size_t n);
void bts_advert_work(struct bts *b);
void bts_advert_again(struct bts *b);
void bts_watch_close(struct bts *b);
int bts_watch_socket(int index);
int bts_advert_pick(unsigned max, const uint8_t *in_use, unsigned n_in_use, int (*claim)(void *ctx, unsigned slot), void *ctx);
#else
static inline struct bts_item *bts_advert_add(struct bts *b, const struct bts_advert *a) { (void)b; (void)a; errno = ENOSYS; return NULL; }
static inline void bts_advert_remove(struct bts_item *item) { (void)item; }
static inline void bts_advert_event(struct bts *b, unsigned ev, const uint8_t *p, size_t n) { (void)b; (void)ev; (void)p; (void)n; }
static inline void bts_advert_work(struct bts *b) { uint64_t t; if (read(b->timer, &t, sizeof(t)) < 0) { /* not due */ } }
static inline void bts_advert_again(struct bts *b) { (void)b; }
static inline void bts_watch_close(struct bts *b) { (void)b; }
#endif

/* channel.c */
#ifndef BTS_NO_LISTEN
struct bts_item *bts_listen_add(struct bts *b, const struct bts_listen *l);
struct bts_item *bts_record_add(struct bts *b, const struct bts_record *r);
void bts_listen_remove(struct bts_item *item);
void bts_listen_work(struct bts *b);
#else
static inline struct bts_item *bts_listen_add(struct bts *b, const struct bts_listen *l) { (void)b; (void)l; errno = ENOSYS; return NULL; }
static inline struct bts_item *bts_record_add(struct bts *b, const struct bts_record *r) { (void)b; (void)r; errno = ENOSYS; return NULL; }
static inline void bts_listen_remove(struct bts_item *item) { (void)item; }
static inline void bts_listen_work(struct bts *b) { (void)b; }
#endif
void bts_connect_work(struct bts *b);
void bts_connect_event(struct bts *b, unsigned ev, const uint8_t *p, size_t n);
int64_t bts_connect_due(struct bts *b);
void bts_connect_drop(struct bts *b);

/* gatt.c */
#ifndef BTS_NO_GATT
struct bts_item *bts_gatt_add(struct bts *b, const struct bts_gatt *g);
void bts_gatt_remove(struct bts_item *item);
void bts_gatt_work(struct bts *b);
int64_t bts_gatt_due(struct bts *b);
void bts_gatt_drop(struct bts *b);
#else
static inline struct bts_item *bts_gatt_add(struct bts *b, const struct bts_gatt *g) { (void)b; (void)g; errno = ENOSYS; return NULL; }
static inline void bts_gatt_remove(struct bts_item *item) { (void)item; }
static inline void bts_gatt_work(struct bts *b) { (void)b; }
static inline int64_t bts_gatt_due(struct bts *b) { (void)b; return 0; }
static inline void bts_gatt_drop(struct bts *b) { (void)b; }
#endif

/* gattc.c */
#ifndef BTS_NO_GATT_CLIENT
void bts_gattc_work(struct bts *b);
int64_t bts_gattc_due(struct bts *b);
void bts_gattc_drop(struct bts *b);
#else
static inline void bts_gattc_work(struct bts *b) { (void)b; }
static inline int64_t bts_gattc_due(struct bts *b) { (void)b; return 0; }
static inline void bts_gattc_drop(struct bts *b) { (void)b; }
#endif

/* sdp.c */
#ifndef BTS_NO_LISTEN
int bts_sdp_publish(struct bts *b, const uint8_t *uuid, unsigned uuid_len, unsigned channel, const char *name, char *file, size_t file_len);
void bts_sdp_unpublish(struct bts *b, const char *file, int fd);
int bts_sdp_socket(const uint8_t addr[6]);
void bts_sdp_work(struct bts *b);
int64_t bts_sdp_due(struct bts *b);
void bts_sdp_drop(struct bts *b);
#else
static inline void bts_sdp_work(struct bts *b) { (void)b; }
static inline int64_t bts_sdp_due(struct bts *b) { (void)b; return 0; }
static inline void bts_sdp_drop(struct bts *b) { (void)b; }
#endif

/* scan.c */
#ifndef BTS_NO_SCAN
#define REPORTS_MAX	16
struct bts_item *bts_scan_add(struct bts *b, const struct bts_scan *s);
void bts_scan_remove(struct bts_item *item);
void bts_scan_event(struct bts *b, unsigned ev, const uint8_t *p, size_t n);
void bts_scan_deliver(struct bts *b);
void bts_scan_work(struct bts *b);
void bts_scan_again(struct bts *b, int adapter_is_new);
int64_t bts_scan_due(struct bts *b);
int bts_ad_match(const uint8_t *data, size_t len, unsigned type, const uint8_t *value, size_t value_len);
#else
static inline struct bts_item *bts_scan_add(struct bts *b, const struct bts_scan *s) { (void)b; (void)s; errno = ENOSYS; return NULL; }
static inline void bts_scan_remove(struct bts_item *item) { (void)item; }
static inline void bts_scan_event(struct bts *b, unsigned ev, const uint8_t *p, size_t n) { (void)b; (void)ev; (void)p; (void)n; }
static inline void bts_scan_deliver(struct bts *b) { (void)b; }
static inline void bts_scan_work(struct bts *b) { (void)b; }
static inline void bts_scan_again(struct bts *b, int adapter_is_new) { (void)b; (void)adapter_is_new; }
static inline int64_t bts_scan_due(struct bts *b) { (void)b; return 0; }
#endif

/* item.c */
void bts_arm(struct bts *b);

/* mgmt.c */
int64_t bts_now_ms(void);
int bts_mgmt_read_one(struct bts *b);
int bts_mgmt_open(void);
int bts_mgmt_cmd(struct bts *b, unsigned index, unsigned op, const void *data, size_t len,
		 void *rsp, size_t rsp_max, size_t *rsp_len);
void bts_mgmt_event(struct bts *b, unsigned ev, unsigned index, const uint8_t *p, size_t n);

/* keys.c */
int bts_keys_load(struct bts *b);
int bts_keys_store(const char *run, const char *key_dir, const char *adapter, const struct bts_newkeys *k);
int bts_keys_forget(const char *run, const char *key_dir, const char *adapter, const char *device);
int bts_keys_count(const char *run, const char *key_dir, const char *bluez_dir, const char *adapter, int counts[4]);
extern const char *bts_bluez_keys;
int bts_seen_get(const char *key_dir, const char *adapter, const char *device);
int bts_seen_put(const char *key_dir, const char *adapter, const char *device, int sum);
void bts_given_drop(struct bts *b, const char *device);
unsigned bts_keys_of(const char *run, const char *key_dir, const char *adapter, const char *device);
#define BTS_KEY_PRESENT	1u
#define BTS_KEY_AUTH	2u
#define BTS_KEY_SC	4u

/* addr.c */
void bts_addr_str(char out[18], const uint8_t addr[6]);
int bts_addr_parse(const char *s, uint8_t addr[6]);
int bts_hex(char c);

/* pairing.c */
#ifndef BTS_NO_PAIRING
struct bts_item *bts_pairing_add(struct bts *b, const struct bts_pairing *p);
void bts_pairing_remove(struct bts_item *item);
void bts_pair_event(struct bts *b, unsigned ev, const uint8_t *p, size_t n);
void bts_pair_work(struct bts *b);
int64_t bts_pair_due(struct bts *b);
int bts_pair_start(struct bts *b, const uint8_t peer[6], int type, void (*done)(struct bts *b, void *ctx, int status), void *ctx);
void bts_pair_cancel(struct bts *b, void *ctx);
void bts_pair_drop(struct bts *b);
void bts_pair_again(struct bts *b);
#else
static inline struct bts_item *bts_pairing_add(struct bts *b, const struct bts_pairing *p) { (void)b; (void)p; errno = ENOSYS; return NULL; }
static inline void bts_pairing_remove(struct bts_item *item) { (void)item; }
static inline void bts_pair_event(struct bts *b, unsigned ev, const uint8_t *p, size_t n) { (void)b; (void)ev; (void)p; (void)n; }
static inline void bts_pair_work(struct bts *b) { (void)b; }
static inline int64_t bts_pair_due(struct bts *b) { (void)b; return 0; }
static inline int bts_pair_start(struct bts *b, const uint8_t peer[6], int type, void (*done)(struct bts *b, void *ctx, int status), void *ctx)
{ (void)b; (void)peer; (void)type; (void)done; (void)ctx; errno = ENOSYS; return -1; }
static inline void bts_pair_cancel(struct bts *b, void *ctx) { (void)b; (void)ctx; }
static inline void bts_pair_drop(struct bts *b) { (void)b; }
static inline void bts_pair_again(struct bts *b) { (void)b; }
#endif

/* helper.c */
int bts_helper(const char *action, int index, int *count);
int bts_helper_msg(const char *action, int index, const char *arg, const void *msg, size_t len);
int bts_helper_ask(const char *action, int index, const char *arg, const void *msg, size_t len, int *answer);
int bts_send_fd(int to, int fd, int count);

/* join.c */
int bts_read_info(struct bts *b, unsigned index, uint8_t addr[6], uint32_t *supported, uint32_t *current);
int bts_dirs(struct bts *b, const char *run_dir, long group);
int bts_setup(struct bts *b);
int bts_foreign(struct bts *b);
int bts_load_keys(struct bts *b);
int bts_set_on(struct bts *b, unsigned op, const char *what);
struct bts_use *bts_use_add(struct bts *b, const uint8_t addr[7], int fd);
void bts_use_end(struct bts_use *u, int end_link);
int bts_use_fd(struct bts *b, int fd);
void bts_use_look(struct bts *b);
int64_t bts_use_due(struct bts *b);
#define USE_LOOK_MS		2000	/* a channel the program closed by itself is noticed within this */
void bts_sweep(struct bts *b);

#endif
