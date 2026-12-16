// SPDX-License-Identifier: BSD-2-Clause
#include <errno.h>
#include <poll.h>

#include "glue.h"
#include "_cgo_export.h"

static void adapter_cb(struct bts *b, enum bts_adapter_state state, void *user) { (void)b; goAdapter((uintptr_t)user, state); }
static void notice_cb(struct bts_item *it, enum bts_item_state state, void *user) { (void)it; goNotice((uintptr_t)user, state); }
static void found_cb(struct bts_item *it, const struct bts_found *d, void *user) { (void)it; goFound((uintptr_t)user, (struct bts_found *)d); }
static void accepted_cb(struct bts_item *it, int fd, const struct bts_peer *p, void *user) { (void)it; goAccepted((uintptr_t)user, fd, (char *)p->address); }
static int allow_cb(struct bts_item *it, const struct bts_peer *p, void *user) { (void)it; return goAllow((uintptr_t)user, (char *)p->address); }
static void paired_cb(struct bts_item *it, const struct bts_peer *p, int ok, void *user) { (void)it; goPaired((uintptr_t)user, (char *)p->address, ok); }
static int read_cb(struct bts_item *it, unsigned c, const struct bts_peer *p, unsigned char *out, void *user)
{ (void)it; return goRead((uintptr_t)user, c, (char *)p->address, out); }
static int write_cb(struct bts_item *it, unsigned c, const struct bts_peer *p, const unsigned char *data, unsigned len, void *user)
{ (void)it; return goWrite((uintptr_t)user, c, (char *)p->address, (unsigned char *)data, len); }
static void subscribed_cb(struct bts_item *it, unsigned c, const struct bts_peer *p, int on, void *user)
{ (void)it; goSubscribed((uintptr_t)user, c, (char *)p->address, on); }
static void done_cb(struct bts *b, int fd, void *user) { int e = errno; (void)b; goDone((uintptr_t)user, fd, e, (char *)bts_why()); }

static const struct bts_events events = { .adapter = adapter_cb };

struct bts *go_join(const char *name, const char *adapter, const char *run_dir, const char *key_dir, uintptr_t h)
{
	struct bts_config c = { .name = name, .adapter = adapter, .events = &events, .user = (void *)h, .run_dir = run_dir, .key_dir = key_dir };

	return bts_join(&c);
}

struct bts_item *go_advertise(struct bts *b, const void *data, unsigned len, const void *rsp, unsigned rsp_len,
			      int connectable, int discoverable, unsigned min_ms, unsigned max_ms, uintptr_t h)
{
	struct bts_spec s = { .kind = BTS_ADVERT, .notice = notice_cb, .user = (void *)h,
			      .advert = { data, len, rsp, rsp_len, connectable, discoverable, min_ms, max_ms } };

	return bts_add(b, &s);
}

struct bts_item *go_scan(struct bts *b, int active, unsigned ad_type, const void *value, unsigned len, unsigned repeat_ms, uintptr_t h)
{
	struct bts_spec s = { .kind = BTS_SCAN, .notice = notice_cb, .user = (void *)h,
			      .scan = { active, (unsigned char)ad_type, value, len, repeat_ms, found_cb } };

	return bts_add(b, &s);
}

struct bts_item *go_listen(struct bts *b, int transport, unsigned number, int security, const void *uuid, unsigned uuid_len,
			   const char *name, uintptr_t h)
{
	struct bts_spec s = { .kind = BTS_LISTEN, .notice = notice_cb, .user = (void *)h,
			      .listen = { transport, number, security, accepted_cb, uuid, uuid_len, name } };

	return bts_add(b, &s);
}

struct bts_item *go_pairing(struct bts *b, unsigned seconds, int ask, uintptr_t h)
{
	struct bts_spec s = { .kind = BTS_PAIRING, .notice = notice_cb, .user = (void *)h,
			      .pairing = { seconds, ask ? allow_cb : NULL, paired_cb } };

	return bts_add(b, &s);
}

struct bts_item *go_gatt(struct bts *b, const void *uuid, unsigned uuid_len, const struct bts_chrc *chrcs, unsigned n, uintptr_t h)
{
	struct bts_spec s = { .kind = BTS_GATT_SERVICE, .notice = notice_cb, .user = (void *)h,
			      .gatt = { uuid, uuid_len, chrcs, n, read_cb, write_cb, subscribed_cb } };

	return bts_add(b, &s);
}

int go_connect(struct bts *b, const char *address, int random, int transport, unsigned number, int security, int pair, uintptr_t h)
{
	struct bts_target t = { address, random, transport, number, security, pair, done_cb, (void *)h };

	return bts_connect(b, &t);
}

int go_errno(void)
{
	return errno;
}

int go_wait(int fd, int ms)
{
	struct pollfd p = { .fd = fd, .events = POLLIN };

	return poll(&p, 1, ms) > 0;
}
