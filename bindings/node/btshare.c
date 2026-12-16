// SPDX-License-Identifier: BSD-2-Clause
/*
 * btshare for Node.js: the addon. index.js is the interface for programs; this file is what it
 * stands on.
 *
 * The addon holds the library, and watches the library's file descriptor in Node's own event
 * loop: the functions that a program gives are called from there, like any other callback. A
 * channel is a Bluetooth socket, which Node's net module does not take, so the addon also reads
 * and writes those (channel*).
 *
 * A GATT client (gattc*) is in two hands: the library's, until the connection has ended, and the
 * program's, until its object has been collected. What is kept for it here is freed when both
 * have let go, so a client that has closed or gone can still be asked, and says that it is not
 * there.
 *
 * Every function here is called on Node's main thread, and so is the library.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <node_api.h>
#include <uv.h>

#include <btshare.h>

#define MAX_CHRCS	8
#define NFN		(3 + 3 * MAX_CHRCS)

struct adapter {
	napi_env env;
	struct bts *b;
	uv_poll_t poll;
	napi_ref on_adapter;
	struct gattc *clients;	/* the ones the library still has */
	struct item *items;	/* what was added and not removed: freed when the adapter is left */
	struct channel *channels;	/* the open ones: they close through the library while the adapter is there */
};

struct item {
	struct item *next;
	struct adapter *a;
	struct bts_item *it;
	napi_ref fn[NFN];	/* 0: state; 1, 2: the kind's own; then read, write, subscribed for each characteristic */
};

struct channel {
	struct channel *next;
	struct adapter *a;	/* NULL: the adapter was left, or the channel was not made by one */
	napi_env env;
	int fd;
	uv_poll_t poll;
	napi_ref on_data;	/* (buffer), or (null) when the other side has closed */
};

struct pending {
	struct adapter *a;
	napi_ref done;
};

struct gattc {
	struct gattc *next;
	struct adapter *a;	/* not to be used when the library has let go: the adapter may have gone */
	struct bts_gattc *g;	/* NULL while it connects, and when it has ended */
	napi_ref connected, disconnected, notified;
	int held;		/* the library may still call */
	int collected;		/* the program's object has gone */
};

/* ---- small things ---- */

#define CHECK(call)	do { if ((call) != napi_ok) { napi_throw_error(env, NULL, "btshare: " #call); return NULL; } } while (0)

static napi_value undefined(napi_env env)
{
	napi_value v;

	napi_get_undefined(env, &v);
	return v;
}

/* Throw the library's failure: its words, with .errno. */
static napi_value fail(napi_env env)
{
	int e = errno;
	napi_value msg, err, code;

	napi_create_string_utf8(env, bts_why(), NAPI_AUTO_LENGTH, &msg);
	napi_create_error(env, NULL, msg, &err);
	napi_create_int32(env, e, &code);
	napi_set_named_property(env, err, "errno", code);
	napi_throw(env, err);
	return NULL;
}

static int has(napi_env env, napi_value o, const char *name, napi_value *out)
{
	napi_valuetype t;

	if (napi_get_named_property(env, o, name, out) != napi_ok || napi_typeof(env, *out, &t) != napi_ok)
		return 0;
	return t != napi_undefined && t != napi_null;
}

static int get_bool(napi_env env, napi_value o, const char *name)
{
	napi_value v;
	bool b = false;

	if (has(env, o, name, &v))
		napi_coerce_to_bool(env, v, &v), napi_get_value_bool(env, v, &b);
	return b;
}

static unsigned get_uint(napi_env env, napi_value o, const char *name, unsigned otherwise)
{
	napi_value v;
	uint32_t n = otherwise;

	if (has(env, o, name, &v))
		napi_get_value_uint32(env, v, &n);
	return n;
}

/* A string property into BUF: 1 if it was there. */
static int get_str(napi_env env, napi_value o, const char *name, char *buf, size_t size)
{
	napi_value v;
	size_t n;

	buf[0] = 0;
	return has(env, o, name, &v) && napi_get_value_string_utf8(env, v, buf, size, &n) == napi_ok;
}

/* Bytes from a Buffer property; index.js has made every UUID and every piece of data one. */
static size_t get_bytes(napi_env env, napi_value o, const char *name, unsigned char *out, size_t max)
{
	napi_value v;
	void *data;
	size_t n;

	if (!has(env, o, name, &v) || napi_get_buffer_info(env, v, &data, &n) != napi_ok || n > max)
		return 0;
	memcpy(out, data, n);
	return n;
}

static napi_ref get_fn(napi_env env, napi_value o, const char *name)
{
	napi_value v;
	napi_valuetype t;
	napi_ref ref = NULL;

	if (has(env, o, name, &v) && napi_typeof(env, v, &t) == napi_ok && t == napi_function)
		napi_create_reference(env, v, 1, &ref);
	return ref;
}

/* Call a program's function from the event loop. Its result, or NULL when it threw (which is reported, not passed on). */
static napi_value call(napi_env env, napi_ref fn, size_t argc, napi_value *argv)
{
	napi_value f, global, result = NULL;

	if (!fn || napi_get_reference_value(env, fn, &f) != napi_ok || !f)
		return NULL;
	napi_get_global(env, &global);
	if (napi_call_function(env, global, f, argc, argv, &result) != napi_ok) {
		napi_value err;
		bool pending;

		if (napi_is_exception_pending(env, &pending) == napi_ok && pending && napi_get_and_clear_last_exception(env, &err) == napi_ok)
			napi_fatal_exception(env, err);	/* as an exception in any other callback */
		return NULL;
	}
	return result;
}

static napi_value str(napi_env env, const char *s)
{
	napi_value v;

	napi_create_string_utf8(env, s, NAPI_AUTO_LENGTH, &v);
	return v;
}

/* ---- what the library calls ---- */

#define SCOPE(env)	napi_handle_scope scope; napi_open_handle_scope(env, &scope)
#define END(env)	napi_close_handle_scope(env, scope)

static void on_adapter(struct bts *b, enum bts_adapter_state state, void *user)
{
	static const char *const names[] = { "gone", "back", "off", "on" };
	struct adapter *a = user;
	napi_value arg;

	(void)b;
	SCOPE(a->env);
	arg = str(a->env, names[state]);
	call(a->env, a->on_adapter, 1, &arg);
	END(a->env);
}

static void on_notice(struct bts_item *it, enum bts_item_state state, void *user)
{
	static const char *const names[] = { "pending", "up", "down" };
	struct item *i = user;
	napi_value arg;

	(void)it;
	SCOPE(i->a->env);
	arg = str(i->a->env, names[state]);
	call(i->a->env, i->fn[0], 1, &arg);
	END(i->a->env);
}

static void on_found(struct bts_item *it, const struct bts_found *d, void *user)
{
	struct item *i = user;
	napi_env env = i->a->env;
	napi_value o, v;

	(void)it;
	SCOPE(env);
	napi_create_object(env, &o);
	napi_set_named_property(env, o, "address", str(env, d->address));
	napi_get_boolean(env, d->random, &v);
	napi_set_named_property(env, o, "random", v);
	napi_create_int32(env, d->rssi, &v);
	napi_set_named_property(env, o, "rssi", v);
	napi_get_boolean(env, d->connectable, &v);
	napi_set_named_property(env, o, "connectable", v);
	napi_create_buffer_copy(env, d->data_len, d->data, NULL, &v);
	napi_set_named_property(env, o, "data", v);
	call(env, i->fn[1], 1, &o);
	END(env);
}

static void on_accepted(struct bts_item *it, int fd, const struct bts_peer *peer, void *user)
{
	struct item *i = user;
	napi_env env = i->a->env;
	napi_value argv[2];

	(void)it;
	SCOPE(env);
	napi_create_int32(env, fd, &argv[0]);
	argv[1] = str(env, peer->address);
	if (!call(env, i->fn[1], 2, argv))
		close(fd);
	END(env);
}

static int on_allow(struct bts_item *it, const struct bts_peer *peer, void *user)
{
	struct item *i = user;
	napi_env env = i->a->env;
	napi_value arg, r;
	bool yes = false;

	(void)it;
	SCOPE(env);
	arg = str(env, peer->address);
	r = call(env, i->fn[1], 1, &arg);
	if (r && napi_coerce_to_bool(env, r, &r) == napi_ok)
		napi_get_value_bool(env, r, &yes);
	END(env);
	return yes;
}

static void on_paired(struct bts_item *it, const struct bts_peer *peer, int ok, void *user)
{
	struct item *i = user;
	napi_env env = i->a->env;
	napi_value argv[2];

	(void)it;
	SCOPE(env);
	argv[0] = str(env, peer->address);
	napi_get_boolean(env, ok, &argv[1]);
	call(env, i->fn[2], 2, argv);
	END(env);
}

static int on_read(struct bts_item *it, unsigned chrc, const struct bts_peer *peer, unsigned char *out, void *user)
{
	struct item *i = user;
	napi_env env = i->a->env;
	napi_value arg, r;
	void *data;
	size_t n;
	int len = -1;

	(void)it;
	if (chrc >= MAX_CHRCS)
		return -1;
	SCOPE(env);
	arg = str(env, peer->address);
	r = call(env, i->fn[3 + 3 * chrc], 1, &arg);	/* index.js makes what the program returns a Buffer, or null to refuse */
	if (r && napi_get_buffer_info(env, r, &data, &n) == napi_ok && n <= 512) {
		memcpy(out, data, n);
		len = (int)n;
	}
	END(env);
	return len;
}

static int on_write(struct bts_item *it, unsigned chrc, const struct bts_peer *peer, const unsigned char *data, unsigned len, void *user)
{
	struct item *i = user;
	napi_env env = i->a->env;
	napi_value argv[2], r;
	bool ok = false;

	(void)it;
	if (chrc >= MAX_CHRCS)
		return -1;
	SCOPE(env);
	argv[0] = str(env, peer->address);
	napi_create_buffer_copy(env, len, data, NULL, &argv[1]);
	r = call(env, i->fn[4 + 3 * chrc], 2, argv);	/* index.js returns true, or false when the program's function threw */
	if (r)
		napi_get_value_bool(env, r, &ok);
	END(env);
	return ok ? 0 : -1;
}

static void on_subscribed(struct bts_item *it, unsigned chrc, const struct bts_peer *peer, int on, void *user)
{
	struct item *i = user;
	napi_env env = i->a->env;
	napi_value argv[2];

	(void)it;
	if (chrc >= MAX_CHRCS)
		return;
	SCOPE(env);
	argv[0] = str(env, peer->address);
	napi_get_boolean(env, on, &argv[1]);
	call(env, i->fn[5 + 3 * chrc], 2, argv);
	END(env);
}

static void on_done(struct bts *b, int fd, void *user)
{
	struct pending *p = user;
	napi_env env = p->a->env;
	int e = errno;
	napi_value argv[2];

	(void)b;
	SCOPE(env);
	if (fd >= 0) {
		napi_get_null(env, &argv[0]);
		napi_create_int32(env, fd, &argv[1]);
	} else {
		napi_value code;

		napi_create_error(env, NULL, str(env, bts_why()), &argv[0]);
		napi_create_int32(env, e, &code);
		napi_set_named_property(env, argv[0], "errno", code);
		napi_get_null(env, &argv[1]);
	}
	if (!call(env, p->done, 2, argv) && fd >= 0)
		close(fd);
	napi_delete_reference(env, p->done);
	free(p);
	END(env);
}

/* An error with the library's words and .errno, for a function that hears how it went. */
static napi_value failure(napi_env env, int e)
{
	napi_value err, code;

	napi_create_error(env, NULL, str(env, bts_why()), &err);
	napi_create_int32(env, e, &code);
	napi_set_named_property(env, err, "errno", code);
	return err;
}

/* The library has let go of a client: it calls no more. The functions go, and the rest when the program's object has. */
static void gattc_release(napi_env env, struct gattc *c, int unlink)
{
	struct gattc **at;

	if (!c->held)
		return;
	c->held = 0;
	c->g = NULL;
	if (unlink) {
		for (at = &c->a->clients; *at && *at != c; at = &(*at)->next)
			;
		if (*at)
			*at = c->next;
	}
	c->a = NULL;
	if (c->connected)
		napi_delete_reference(env, c->connected);
	if (c->disconnected)
		napi_delete_reference(env, c->disconnected);
	if (c->notified)
		napi_delete_reference(env, c->notified);
	c->connected = c->disconnected = c->notified = NULL;
	if (c->collected)
		free(c);
}

/* connected(error): null, or why not. */
static void on_gattc_connected(struct bts *b, struct bts_gattc *g, void *user)
{
	struct gattc *c = user;
	napi_env env = c->a->env;
	int e = errno;
	napi_value arg;

	(void)b;
	SCOPE(env);
	if (g) {
		c->g = g;
		napi_get_null(env, &arg);
		call(env, c->connected, 1, &arg);	/* the program may close it in there */
	} else {
		arg = failure(env, e);
		call(env, c->connected, 1, &arg);
		gattc_release(env, c, 1);	/* the library frees its own after this */
	}
	END(env);
}

static void on_gattc_disconnected(struct bts_gattc *g, void *user)
{
	struct gattc *c = user;
	napi_env env = c->a->env;

	(void)g;
	SCOPE(env);
	c->g = NULL;	/* from here on a call finds no client, also one from the function below */
	call(env, c->disconnected, 0, NULL);
	gattc_release(env, c, 1);
	END(env);
}

static void on_gattc_notified(struct bts_gattc *g, unsigned handle, const unsigned char *data, unsigned len, void *user)
{
	struct gattc *c = user;
	napi_env env = c->a->env;
	napi_value argv[2];

	(void)g;
	SCOPE(env);
	napi_create_uint32(env, handle, &argv[0]);
	napi_create_buffer_copy(env, len, data, NULL, &argv[1]);
	call(env, c->notified, 2, argv);
	END(env);
}

/* The answer to a read: done(status, buffer), the buffer null when the status is not 0. Also called when the connection ends first. */
static void on_gattc_read(struct bts_gattc *g, int status, const unsigned char *data, unsigned len, void *user)
{
	struct pending *p = user;
	napi_env env = p->a->env;
	napi_value argv[2];

	(void)g;
	SCOPE(env);
	napi_create_int32(env, status, &argv[0]);
	if (status)
		napi_get_null(env, &argv[1]);
	else
		napi_create_buffer_copy(env, len, data, NULL, &argv[1]);
	call(env, p->done, 2, argv);
	napi_delete_reference(env, p->done);
	free(p);
	END(env);
}

static void on_gattc_done(struct bts_gattc *g, int status, void *user)
{
	struct pending *p = user;
	napi_env env = p->a->env;
	napi_value arg;

	(void)g;
	SCOPE(env);
	napi_create_int32(env, status, &arg);
	call(env, p->done, 1, &arg);
	napi_delete_reference(env, p->done);
	free(p);
	END(env);
}

/* ---- the adapter ---- */

static void on_poll(uv_poll_t *h, int status, int events)
{
	struct adapter *a = h->data;

	(void)status;
	(void)events;
	if (a->b)
		bts_dispatch(a->b);
}

static void closed(uv_handle_t *h)
{
	free(h->data);
}

static struct adapter *adapter_arg(napi_env env, napi_callback_info info, size_t *argc, napi_value *argv)
{
	struct adapter *a = NULL;

	if (napi_get_cb_info(env, info, argc, argv, NULL, NULL) != napi_ok || *argc < 1 ||
	    napi_get_value_external(env, argv[0], (void **)&a) != napi_ok || !a || !a->b) {
		napi_throw_error(env, NULL, "btshare: the adapter was left");
		return NULL;
	}
	return a;
}

static napi_value js_join(napi_env env, napi_callback_info info)
{
	static const struct bts_events events = { .adapter = on_adapter };
	char name[64], adapter[32], run_dir[200], key_dir[200];
	struct bts_config c = { .name = name, .events = &events };
	size_t argc = 1;
	napi_value argv[1], out;
	uv_loop_t *loop;
	struct adapter *a;

	CHECK(napi_get_cb_info(env, info, &argc, argv, NULL, NULL));
	get_str(env, argv[0], "name", name, sizeof(name));
	if (get_str(env, argv[0], "adapter", adapter, sizeof(adapter)))
		c.adapter = adapter;
	if (get_str(env, argv[0], "runDir", run_dir, sizeof(run_dir)))
		c.run_dir = run_dir;
	if (get_str(env, argv[0], "keyDir", key_dir, sizeof(key_dir)))
		c.key_dir = key_dir;
	a = calloc(1, sizeof(*a));
	if (!a)
		return NULL;
	a->env = env;
	c.user = a;
	a->b = bts_join(&c);
	if (!a->b) {
		int e = errno;

		free(a);
		errno = e;
		return fail(env);
	}
	a->on_adapter = get_fn(env, argv[0], "onAdapter");
	CHECK(napi_get_uv_event_loop(env, &loop));
	uv_poll_init(loop, &a->poll, bts_fd(a->b));
	a->poll.data = a;
	uv_poll_start(&a->poll, UV_READABLE, on_poll);
	uv_unref((uv_handle_t *)&a->poll);	/* joined, the program may still end; index.js holds it open while there is something to wait for */
	CHECK(napi_create_external(env, a, NULL, NULL, &out));
	return out;
}

static void item_free(napi_env env, struct item *i);

static napi_value js_leave(napi_env env, napi_callback_info info)
{
	size_t argc = 1;
	napi_value argv[1];
	struct adapter *a = NULL;

	if (napi_get_cb_info(env, info, &argc, argv, NULL, NULL) != napi_ok || napi_get_value_external(env, argv[0], (void **)&a) != napi_ok ||
	    !a || !a->b)
		return undefined(env);
	uv_poll_stop(&a->poll);
	bts_leave(a->b);	/* the reads and writes that wait are answered in here: the connection has gone */
	a->b = NULL;
	while (a->items) {	/* the library has removed them with the adapter: what we kept for them goes too */
		struct item *i = a->items;

		a->items = i->next;
		item_free(env, i);
	}
	for (struct channel *c = a->channels; c; c = c->next)
		c->a = NULL;	/* they stay open, and the adapter will not be there when they close */
	a->channels = NULL;
	while (a->clients) {	/* the library has freed its clients, without a word */
		struct gattc *c = a->clients;

		a->clients = c->next;
		gattc_release(env, c, 0);
	}
	if (a->on_adapter)
		napi_delete_reference(env, a->on_adapter);
	uv_close((uv_handle_t *)&a->poll, closed);	/* frees the adapter when the loop has let go of it */
	return undefined(env);
}

/* While the program waits for something of the adapter's, it must not end: (adapter, true or false). */
static napi_value js_hold(napi_env env, napi_callback_info info)
{
	size_t argc = 2;
	napi_value argv[2];
	struct adapter *a = adapter_arg(env, info, &argc, argv);
	bool on = false;

	if (!a)
		return NULL;
	napi_get_value_bool(env, argv[1], &on);
	if (on)
		uv_ref((uv_handle_t *)&a->poll);
	else
		uv_unref((uv_handle_t *)&a->poll);
	return undefined(env);
}

static napi_value js_info(napi_env env, napi_callback_info info)
{
	size_t argc = 1;
	napi_value argv[1], o, v;
	struct adapter *a = adapter_arg(env, info, &argc, argv);

	if (!a)
		return NULL;
	napi_create_object(env, &o);
	napi_set_named_property(env, o, "address", str(env, bts_adapter(a->b)));
	napi_create_int32(env, bts_index(a->b), &v);
	napi_set_named_property(env, o, "index", v);
	napi_create_int32(env, bts_keys(a->b), &v);
	napi_set_named_property(env, o, "keys", v);
	return o;
}

/* ---- items: add(adapter, kind, options) ---- */

static void item_free(napi_env env, struct item *i)
{
	int k;

	for (k = 0; k < NFN; k++)
		if (i->fn[k])
			napi_delete_reference(env, i->fn[k]);
	free(i);
}

static napi_value js_add(napi_env env, napi_callback_info info)
{
	size_t argc = 3;
	napi_value argv[3], o, list, out;
	struct adapter *a = adapter_arg(env, info, &argc, argv);
	struct bts_spec spec = { 0 };
	struct bts_chrc chrcs[MAX_CHRCS];
	unsigned char data[31], rsp[31], uuid[16], cu[MAX_CHRCS][16], value[31];
	char kind[16], transport[16], name[64];
	struct item *i;
	uint32_t n = 0, k;

	if (!a)
		return NULL;
	napi_get_value_string_utf8(env, argv[1], kind, sizeof(kind), NULL);
	o = argv[2];
	i = calloc(1, sizeof(*i));
	if (!i)
		return NULL;
	i->a = a;
	i->fn[0] = get_fn(env, o, "onState");
	spec.notice = on_notice;
	spec.user = i;
	get_str(env, o, "transport", transport, sizeof(transport));
	if (!strcmp(kind, "advert")) {
		spec.kind = BTS_ADVERT;
		spec.advert.data = data;
		spec.advert.data_len = (unsigned)get_bytes(env, o, "data", data, sizeof(data));
		spec.advert.scan_rsp = rsp;
		spec.advert.scan_rsp_len = (unsigned)get_bytes(env, o, "scanResponse", rsp, sizeof(rsp));
		spec.advert.connectable = spec.advert.discoverable = get_bool(env, o, "connectable");
		spec.advert.min_ms = get_uint(env, o, "minMs", 0);
		spec.advert.max_ms = get_uint(env, o, "maxMs", spec.advert.min_ms);
	} else if (!strcmp(kind, "scan")) {
		spec.kind = BTS_SCAN;
		spec.scan.active = get_bool(env, o, "active");
		spec.scan.ad_type = (unsigned char)get_uint(env, o, "adType", 0);
		spec.scan.value = value;
		spec.scan.value_len = (unsigned)get_bytes(env, o, "value", value, sizeof(value));
		spec.scan.repeat_ms = get_uint(env, o, "repeatMs", 0);
		spec.scan.found = on_found;
		i->fn[1] = get_fn(env, o, "found");
	} else if (!strcmp(kind, "listen")) {
		spec.kind = BTS_LISTEN;
		spec.listen.transport = !strcmp(transport, "rfcomm") ? BTS_RFCOMM : BTS_L2CAP;
		spec.listen.number = get_uint(env, o, "number", 0);
		spec.listen.security = get_bool(env, o, "encrypted") ? BTS_SEC_ENCRYPTED : BTS_SEC_NONE;
		spec.listen.accepted = on_accepted;
		spec.listen.service_uuid_len = (unsigned)get_bytes(env, o, "serviceUuid", uuid, sizeof(uuid));
		spec.listen.service_uuid = spec.listen.service_uuid_len ? uuid : NULL;
		spec.listen.service_name = get_str(env, o, "serviceName", name, sizeof(name)) ? name : NULL;
		i->fn[1] = get_fn(env, o, "accepted");
	} else if (!strcmp(kind, "pairing")) {
		spec.kind = BTS_PAIRING;
		spec.pairing.seconds = get_uint(env, o, "seconds", 0);
		i->fn[1] = get_fn(env, o, "allow");
		i->fn[2] = get_fn(env, o, "paired");
		spec.pairing.allow = i->fn[1] ? on_allow : NULL;
		spec.pairing.paired = on_paired;
	} else if (!strcmp(kind, "gatt") && has(env, o, "characteristics", &list) && napi_get_array_length(env, list, &n) == napi_ok && n <= MAX_CHRCS) {
		spec.kind = BTS_GATT_SERVICE;
		spec.gatt.uuid = uuid;
		spec.gatt.uuid_len = (unsigned)get_bytes(env, o, "uuid", uuid, sizeof(uuid));
		for (k = 0; k < n; k++) {
			napi_value c;

			napi_get_element(env, list, k, &c);
			chrcs[k].uuid = cu[k];
			chrcs[k].uuid_len = (unsigned)get_bytes(env, c, "uuid", cu[k], sizeof(cu[k]));
			i->fn[3 + 3 * k] = get_fn(env, c, "read");
			i->fn[4 + 3 * k] = get_fn(env, c, "write");
			i->fn[5 + 3 * k] = get_fn(env, c, "subscribed");
			chrcs[k].properties = (i->fn[3 + 3 * k] ? BTS_CHRC_READ : 0) | (i->fn[4 + 3 * k] ? BTS_CHRC_WRITE : 0) |
					      (get_bool(env, c, "notify") ? BTS_CHRC_NOTIFY : 0);
			chrcs[k].encrypted = get_bool(env, c, "encrypted");
		}
		spec.gatt.chrcs = chrcs;
		spec.gatt.n_chrcs = n;
		spec.gatt.read = on_read;
		spec.gatt.write = on_write;
		spec.gatt.subscribed = on_subscribed;
	} else {
		item_free(env, i);
		napi_throw_error(env, NULL, "btshare: no such kind of thing to add");
		return NULL;
	}
	i->it = bts_add(a->b, &spec);
	if (!i->it) {
		int e = errno;

		item_free(env, i);
		errno = e;
		return fail(env);
	}
	i->next = a->items;
	a->items = i;
	CHECK(napi_create_external(env, i, NULL, NULL, &out));
	return out;
}

static struct item *item_arg(napi_env env, napi_callback_info info, size_t *argc, napi_value *argv)
{
	struct item *i = NULL;

	if (napi_get_cb_info(env, info, argc, argv, NULL, NULL) != napi_ok || *argc < 1 || napi_get_value_external(env, argv[0], (void **)&i) != napi_ok)
		return NULL;
	return i;
}

/* remove(item): after it the item must not be used again; index.js sees to that. */
static napi_value js_remove(napi_env env, napi_callback_info info)
{
	size_t argc = 1;
	napi_value argv[1];
	struct item *i = item_arg(env, info, &argc, argv);

	if (i && i->it) {
		struct item **at;

		if (i->a->b)
			bts_remove(i->it);
		i->it = NULL;
		for (at = &i->a->items; *at && *at != i; at = &(*at)->next)
			;
		if (*at)
			*at = i->next;
		item_free(env, i);
	}
	return undefined(env);
}

static napi_value js_state(napi_env env, napi_callback_info info)
{
	static const char *const names[] = { "pending", "up", "down" };
	size_t argc = 1;
	napi_value argv[1];
	struct item *i = item_arg(env, info, &argc, argv);

	return str(env, i && i->it && i->a->b ? names[bts_state(i->it)] : "removed");
}

static napi_value js_number(napi_env env, napi_callback_info info)
{
	size_t argc = 1;
	napi_value argv[1], v;
	struct item *i = item_arg(env, info, &argc, argv);

	napi_create_uint32(env, i && i->it && i->a->b ? bts_number(i->it) : 0, &v);
	return v;
}

static napi_value js_notify(napi_env env, napi_callback_info info)
{
	size_t argc = 3, n;
	napi_value argv[3];
	struct item *i = item_arg(env, info, &argc, argv);
	uint32_t chrc = 0;
	void *data;

	if (!i || !i->it || !i->a->b || argc < 3 || napi_get_value_uint32(env, argv[1], &chrc) != napi_ok ||
	    napi_get_buffer_info(env, argv[2], &data, &n) != napi_ok) {
		napi_throw_error(env, NULL, "btshare: notify(item, characteristic, buffer)");
		return NULL;
	}
	if (bts_notify(i->it, chrc, data, (unsigned)n) < 0)
		return fail(env);
	return undefined(env);
}

/* ---- connections ---- */

static napi_value js_connect(napi_env env, napi_callback_info info)
{
	size_t argc = 3;
	napi_value argv[3];
	struct adapter *a = adapter_arg(env, info, &argc, argv);
	char address[32], transport[16];
	struct bts_target t = { .address = address };
	struct pending *p;

	if (!a)
		return NULL;
	get_str(env, argv[1], "address", address, sizeof(address));
	get_str(env, argv[1], "transport", transport, sizeof(transport));
	t.transport = !strcmp(transport, "rfcomm") ? BTS_RFCOMM : !strcmp(transport, "gatt") ? BTS_GATT : BTS_L2CAP;
	t.random = get_bool(env, argv[1], "random");
	t.number = get_uint(env, argv[1], "number", 0);
	t.security = get_bool(env, argv[1], "encrypted") ? BTS_SEC_ENCRYPTED : BTS_SEC_NONE;
	t.pair = get_bool(env, argv[1], "pair");
	p = calloc(1, sizeof(*p));
	if (!p)
		return NULL;
	p->a = a;
	CHECK(napi_create_reference(env, argv[2], 1, &p->done));
	t.done = on_done;
	t.user = p;
	if (bts_connect(a->b, &t) < 0) {
		int e = errno;

		napi_delete_reference(env, p->done);
		free(p);
		errno = e;
		return fail(env);
	}
	return undefined(env);
}

static napi_value js_forget(napi_env env, napi_callback_info info)
{
	size_t argc = 2;
	napi_value argv[2];
	struct adapter *a = adapter_arg(env, info, &argc, argv);
	char address[32];

	if (!a)
		return NULL;
	napi_get_value_string_utf8(env, argv[1], address, sizeof(address), NULL);
	if (bts_forget(a->b, address) < 0)
		return fail(env);
	return undefined(env);
}

/* ---- a GATT client ---- */

static void gattc_collected(napi_env env, void *data, void *hint)
{
	struct gattc *c = data;

	(void)env;
	(void)hint;
	c->collected = 1;
	if (!c->held)
		free(c);
}

/*
 * gattConnect(adapter, options): the client, which is not there until options.connected(error)
 * has been called with null. After that, options.notified(handle, buffer), and
 * options.disconnected() when the connection has gone from the other side.
 */
static napi_value js_gatt_connect(napi_env env, napi_callback_info info)
{
	size_t argc = 2;
	napi_value argv[2], out;
	struct adapter *a = adapter_arg(env, info, &argc, argv);
	char address[32];
	struct bts_gatt_target t = { .address = address, .connected = on_gattc_connected, .disconnected = on_gattc_disconnected,
				     .notified = on_gattc_notified };
	struct gattc *c;

	if (!a)
		return NULL;
	if (argc < 2 || !get_str(env, argv[1], "address", address, sizeof(address))) {
		napi_throw_type_error(env, NULL, "btshare: a GATT connection needs an address");
		return NULL;
	}
	t.random = get_bool(env, argv[1], "random");
	t.security = get_bool(env, argv[1], "encrypted") ? BTS_SEC_ENCRYPTED : BTS_SEC_NONE;
	t.pair = get_bool(env, argv[1], "pair");
	c = calloc(1, sizeof(*c));
	if (!c)
		return NULL;
	if (napi_create_external(env, c, gattc_collected, NULL, &out) != napi_ok) {
		free(c);
		napi_throw_error(env, NULL, "btshare: no room for a GATT client");
		return NULL;
	}
	/* from here on C is freed when OUT is collected, and not before the library has let go of it */
	c->a = a;
	c->connected = get_fn(env, argv[1], "connected");
	c->disconnected = get_fn(env, argv[1], "disconnected");
	c->notified = get_fn(env, argv[1], "notified");
	c->held = 1;
	c->next = a->clients;
	a->clients = c;
	t.user = c;
	if (bts_gatt_connect(a->b, &t) < 0) {
		int e = errno;

		gattc_release(env, c, 1);
		errno = e;
		return fail(env);
	}
	return out;
}

/* The client of a call, or NULL with an exception when it is not connected: closed, gone, or not there yet. */
static struct gattc *gattc_arg(napi_env env, napi_callback_info info, size_t *argc, napi_value *argv, size_t need)
{
	struct gattc *c = NULL;
	napi_value msg, err, code;

	if (napi_get_cb_info(env, info, argc, argv, NULL, NULL) != napi_ok || *argc < need) {
		napi_throw_type_error(env, NULL, "btshare: a call on a GATT client lacks an argument");
		return NULL;
	}
	if (napi_get_value_external(env, argv[0], (void **)&c) == napi_ok && c && c->g)
		return c;
	napi_create_string_utf8(env, "the GATT connection is not there", NAPI_AUTO_LENGTH, &msg);
	napi_create_error(env, NULL, msg, &err);
	napi_create_int32(env, ENOTCONN, &code);
	napi_set_named_property(env, err, "errno", code);
	napi_throw(env, err);
	return NULL;
}

static napi_value uuid_buffer(napi_env env, const unsigned char *uuid, unsigned len)
{
	napi_value v;

	if (len != 2 && len != 16)	/* a characteristic outside every service that was found has none */
		napi_get_null(env, &v);
	else
		napi_create_buffer_copy(env, len, uuid, NULL, &v);
	return v;
}

static void set_uint(napi_env env, napi_value o, const char *name, unsigned n)
{
	napi_value v;

	napi_create_uint32(env, n, &v);
	napi_set_named_property(env, o, name, v);
}

/* gattcTable(client): { mtu, characteristics, descriptors }, the UUIDs as Buffers. */
static napi_value js_gattc_table(napi_env env, napi_callback_info info)
{
	size_t argc = 1;
	napi_value argv[1], out, list, o;
	struct gattc *c = gattc_arg(env, info, &argc, argv, 1);
	const struct bts_gattc_chrc *chrcs;
	const struct bts_gattc_desc *descs;
	unsigned n, k;

	if (!c)
		return NULL;
	CHECK(napi_create_object(env, &out));
	set_uint(env, out, "mtu", bts_gattc_mtu(c->g));
	n = bts_gattc_table(c->g, &chrcs);
	CHECK(napi_create_array_with_length(env, n, &list));
	for (k = 0; k < n; k++) {
		CHECK(napi_create_object(env, &o));
		set_uint(env, o, "handle", chrcs[k].handle);
		set_uint(env, o, "properties", chrcs[k].properties);
		napi_set_named_property(env, o, "uuid", uuid_buffer(env, chrcs[k].uuid, chrcs[k].uuid_len));
		napi_set_named_property(env, o, "serviceUuid", uuid_buffer(env, chrcs[k].service, chrcs[k].service_len));
		set_uint(env, o, "serviceHandle", chrcs[k].service_handle);
		napi_set_element(env, list, k, o);
	}
	napi_set_named_property(env, out, "characteristics", list);
	n = bts_gattc_descriptors(c->g, &descs);
	CHECK(napi_create_array_with_length(env, n, &list));
	for (k = 0; k < n; k++) {
		CHECK(napi_create_object(env, &o));
		set_uint(env, o, "handle", descs[k].handle);
		set_uint(env, o, "characteristic", descs[k].characteristic);
		napi_set_named_property(env, o, "uuid", uuid_buffer(env, descs[k].uuid, descs[k].uuid_len));
		napi_set_element(env, list, k, o);
	}
	napi_set_named_property(env, out, "descriptors", list);
	return out;
}

/* The function that hears the answer of a request, kept until the library has called it: it always does, if only at the end. */
static struct pending *gattc_pending(napi_env env, struct gattc *c, napi_value fn)
{
	struct pending *p;
	napi_valuetype t;

	if (napi_typeof(env, fn, &t) != napi_ok || t != napi_function) {
		napi_throw_type_error(env, NULL, "btshare: a request of a GATT client needs a function for the answer");
		return NULL;
	}
	p = calloc(1, sizeof(*p));
	if (!p || napi_create_reference(env, fn, 1, &p->done) != napi_ok) {
		free(p);
		napi_throw_error(env, NULL, "btshare: no room for a request");
		return NULL;
	}
	p->a = c->a;
	return p;
}

static napi_value gattc_asked(napi_env env, struct pending *p, int r)
{
	if (r < 0) {
		int e = errno;

		napi_delete_reference(env, p->done);
		free(p);
		errno = e;
		return fail(env);
	}
	return undefined(env);
}

/* gattcRead(client, handle, done): done(status, buffer). */
static napi_value js_gattc_read(napi_env env, napi_callback_info info)
{
	size_t argc = 3;
	napi_value argv[3];
	struct gattc *c = gattc_arg(env, info, &argc, argv, 3);
	uint32_t handle = 0;
	struct pending *p;

	if (!c)
		return NULL;
	if (napi_get_value_uint32(env, argv[1], &handle) != napi_ok) {
		napi_throw_type_error(env, NULL, "btshare: a handle is a number");
		return NULL;
	}
	p = gattc_pending(env, c, argv[2]);
	if (!p)
		return NULL;
	return gattc_asked(env, p, bts_gattc_read(c->g, handle, on_gattc_read, p));
}

/* gattcWrite(client, handle, buffer, withAnswer, done): done(status). */
static napi_value js_gattc_write(napi_env env, napi_callback_info info)
{
	size_t argc = 5, n;
	napi_value argv[5];
	struct gattc *c = gattc_arg(env, info, &argc, argv, 5);
	uint32_t handle = 0;
	bool with_answer = true;
	struct pending *p;
	void *data;

	if (!c)
		return NULL;
	if (napi_get_value_uint32(env, argv[1], &handle) != napi_ok || napi_get_buffer_info(env, argv[2], &data, &n) != napi_ok ||
	    napi_get_value_bool(env, argv[3], &with_answer) != napi_ok) {
		napi_throw_type_error(env, NULL, "btshare: gattcWrite(client, handle, buffer, withAnswer, done)");
		return NULL;
	}
	if (n > 512) {	/* the library's own limit, and its word for it; here so that the length fits its unsigned */
		napi_throw_range_error(env, NULL, "btshare: a write holds at most 512 bytes");
		return NULL;
	}
	p = gattc_pending(env, c, argv[4]);
	if (!p)
		return NULL;
	return gattc_asked(env, p, bts_gattc_write(c->g, handle, data, (unsigned)n, with_answer, on_gattc_done, p));
}

/* gattcSubscribe(client, handle, on, done): done(status). */
static napi_value js_gattc_subscribe(napi_env env, napi_callback_info info)
{
	size_t argc = 4;
	napi_value argv[4];
	struct gattc *c = gattc_arg(env, info, &argc, argv, 4);
	uint32_t handle = 0;
	bool on = true;
	struct pending *p;

	if (!c)
		return NULL;
	if (napi_get_value_uint32(env, argv[1], &handle) != napi_ok || napi_get_value_bool(env, argv[2], &on) != napi_ok) {
		napi_throw_type_error(env, NULL, "btshare: gattcSubscribe(client, handle, on, done)");
		return NULL;
	}
	p = gattc_pending(env, c, argv[3]);
	if (!p)
		return NULL;
	return gattc_asked(env, p, bts_gattc_subscribe(c->g, handle, on, on_gattc_done, p));
}

/* gattcClose(client): ends it from this side. What still waits for an answer hears -1, a little later; nothing else is called. */
static napi_value js_gattc_close(napi_env env, napi_callback_info info)
{
	size_t argc = 1;
	napi_value argv[1];
	struct gattc *c = NULL;

	if (napi_get_cb_info(env, info, &argc, argv, NULL, NULL) != napi_ok || argc < 1 ||
	    napi_get_value_external(env, argv[0], (void **)&c) != napi_ok || !c || !c->g)
		return undefined(env);
	bts_gattc_close(c->g);	/* the library frees it from its next round, and calls neither disconnected nor notified again */
	gattc_release(env, c, 1);
	return undefined(env);
}

/* ---- channels ---- */

static void channel_poll(uv_poll_t *h, int status, int events)
{
	struct channel *c = h->data;
	napi_env env = c->env;
	char buf[4096];
	napi_value arg;
	ssize_t n;

	(void)events;
	SCOPE(env);
	n = status < 0 ? 0 : read(c->fd, buf, sizeof(buf));
	if (n < 0 && (errno == EAGAIN || errno == EINTR)) {
		END(env);
		return;
	}
	if (n > 0)
		napi_create_buffer_copy(env, (size_t)n, buf, NULL, &arg);
	else {
		napi_get_null(env, &arg);	/* closed, or broken: no more will come */
		uv_poll_stop(&c->poll);
	}
	call(env, c->on_data, 1, &arg);
	END(env);
}

/* channelOpen(fd, onData [, adapter]): the channel, reading from now on. ADAPTER: the one that handed out the fd. */
static napi_value js_channel_open(napi_env env, napi_callback_info info)
{
	size_t argc = 3;
	napi_value argv[3], out;
	struct adapter *a = NULL;
	struct channel *c = calloc(1, sizeof(*c));
	uv_loop_t *loop;
	int32_t fd = -1;

	if (!c)
		return NULL;
	CHECK(napi_get_cb_info(env, info, &argc, argv, NULL, NULL));
	napi_get_value_int32(env, argv[0], &fd);
	c->env = env;
	c->fd = fd;
	CHECK(napi_create_reference(env, argv[1], 1, &c->on_data));
	CHECK(napi_get_uv_event_loop(env, &loop));
	if (uv_poll_init(loop, &c->poll, fd) < 0) {
		napi_delete_reference(env, c->on_data);
		free(c);
		napi_throw_error(env, NULL, "btshare: not a channel");
		return NULL;
	}
	c->poll.data = c;
	if (argc >= 3 && napi_get_value_external(env, argv[2], (void **)&a) == napi_ok && a && a->b) {
		c->a = a;
		c->next = a->channels;
		a->channels = c;
	}
	uv_poll_start(&c->poll, UV_READABLE, channel_poll);
	CHECK(napi_create_external(env, c, NULL, NULL, &out));
	return out;
}

static struct channel *channel_arg(napi_env env, napi_callback_info info, size_t *argc, napi_value *argv)
{
	struct channel *c = NULL;

	if (napi_get_cb_info(env, info, argc, argv, NULL, NULL) != napi_ok || napi_get_value_external(env, argv[0], (void **)&c) != napi_ok)
		return NULL;
	return c;
}

/* channelWrite(channel, buffer): how many bytes went; fewer than given, or 0, when the channel takes no more just now. */
static napi_value js_channel_write(napi_env env, napi_callback_info info)
{
	size_t argc = 2, n;
	napi_value argv[2], v;
	struct channel *c = channel_arg(env, info, &argc, argv);
	void *data;
	ssize_t w;

	if (!c || c->fd < 0 || napi_get_buffer_info(env, argv[1], &data, &n) != napi_ok) {
		napi_throw_error(env, NULL, "btshare: the channel is closed");
		return NULL;
	}
	w = write(c->fd, data, n);
	if (w < 0 && errno != EAGAIN) {
		napi_throw_error(env, NULL, strerror(errno));
		return NULL;
	}
	napi_create_int32(env, w < 0 ? 0 : (int32_t)w, &v);
	return v;
}

static napi_value js_channel_close(napi_env env, napi_callback_info info)
{
	size_t argc = 1;
	napi_value argv[1];
	struct channel *c = channel_arg(env, info, &argc, argv);

	if (c && c->fd >= 0) {
		uv_poll_stop(&c->poll);
		if (c->a && c->a->b) {
			struct channel **at;

			for (at = &c->a->channels; *at && *at != c; at = &(*at)->next)
				;
			if (*at)
				*at = c->next;
			bts_disconnect(c->a->b, c->fd);	/* closes it, and ends the library's record of the channel: a plain close() would leave that until the adapter is left */
			c->a = NULL;
		} else
			close(c->fd);
		c->fd = -1;
		napi_delete_reference(env, c->on_data);
		uv_close((uv_handle_t *)&c->poll, closed);
	}
	return undefined(env);
}

static napi_value init(napi_env env, napi_value exports)
{
	static const struct { const char *name; napi_callback fn; } fns[] = {
		{ "join", js_join }, { "leave", js_leave }, { "hold", js_hold }, { "info", js_info }, { "add", js_add },
		{ "remove", js_remove }, { "state", js_state }, { "number", js_number }, { "notify", js_notify },
		{ "connect", js_connect }, { "forget", js_forget }, { "channelOpen", js_channel_open },
		{ "channelWrite", js_channel_write }, { "channelClose", js_channel_close },
		{ "gattConnect", js_gatt_connect }, { "gattcTable", js_gattc_table }, { "gattcRead", js_gattc_read },
		{ "gattcWrite", js_gattc_write }, { "gattcSubscribe", js_gattc_subscribe }, { "gattcClose", js_gattc_close },
	};
	napi_value v;
	size_t k;

	for (k = 0; k < sizeof(fns) / sizeof(fns[0]); k++) {
		napi_create_function(env, fns[k].name, NAPI_AUTO_LENGTH, fns[k].fn, NULL, &v);
		napi_set_named_property(env, exports, fns[k].name, v);
	}
	napi_create_int32(env, bts_abi(), &v);
	napi_set_named_property(env, exports, "abi", v);
	return exports;
}

NAPI_MODULE(NODE_GYP_MODULE_NAME, init)
