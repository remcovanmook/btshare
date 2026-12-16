// SPDX-License-Identifier: BSD-2-Clause
/*
 * btshare for Lua 5.4: require "btshare".
 *
 *   local btshare = require "btshare"
 *   local bt = assert(btshare.join { name = "myprogram", adapter = "hci0" })
 *   bt:advertise { name = "my-name", connectable = true }
 *   bt:scan { active = true, found = function(device) print(device.address, device.name) end }
 *   bt:run(10)
 *   bt:leave()
 *
 * The library starts no threads: the functions that the program gives are called from
 * bt:dispatch(), and so from bt:run(). A call that fails returns nil, the library's words for
 * it, and the errno. Lua has no sockets of its own, so a channel is its file descriptor, with
 * btshare.read, btshare.write and btshare.close for it. README.md has the rest.
 *
 * Built as a module that holds the library (the Makefile here), or compiled into an interpreter.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <lauxlib.h>
#include <lua.h>

#include <btshare.h>

#define ADAPTER	"btshare.adapter"
#define ITEM	"btshare.item"
#define GATTC	"btshare.gattc"
#define MAX_CHRCS	8

struct adapter {
	struct bts *b;
	lua_State *L;	/* the main thread: where the program's functions are called */
	int on_adapter;	/* a function in the registry, or LUA_NOREF */
	int self;	/* this userdata, while joined: an adapter with items stays alive */
	struct client *clients;	/* the GATT clients that the library still has */
	struct item *items;	/* the items that the library still has */
};

struct item {
	struct item *next;
	struct bts_item *it;
	struct adapter *a;
	int fn[3 + 3 * MAX_CHRCS];	/* the program's functions for it, in the registry */
	int self;			/* this userdata, while the item is there */
	int transport;
};

/*
 * A GATT client. The library's client, G, is there from the moment the connection is made until
 * it goes, is closed, or the adapter is left: G is NULL at any other time, and nothing here
 * touches the library's client then. What the device has is read once, when the connection is
 * made, and kept with the userdata (its user values), so it can be asked for at any time.
 */
struct client {
	struct bts_gattc *g;
	struct adapter *a;
	struct client *next;	/* in the adapter's list, while SELF is held */
	int done, notified, disconnected;	/* the program's functions, in the registry */
	int self;		/* this userdata, while the library may call for it */
	unsigned mtu;
};

/* A read, a write or a subscription that waits for its answer. It outlives a client that was closed, not the adapter. */
struct request {
	struct adapter *a;
	int fn;
};

/* ---- small things ---- */

static int fail(lua_State *L)
{
	int e = errno;

	lua_pushnil(L);
	lua_pushstring(L, bts_why());
	lua_pushinteger(L, e);
	return 3;
}

static int64_t now_ms(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

/* The field NAME of the table at 1 as a function in the registry, or LUA_NOREF. */
static int fn_field(lua_State *L, int t, const char *name)
{
	if (lua_getfield(L, t, name) != LUA_TFUNCTION) {
		lua_pop(L, 1);
		return LUA_NOREF;
	}
	return luaL_ref(L, LUA_REGISTRYINDEX);
}

static int bool_field(lua_State *L, int t, const char *name)
{
	int v;

	lua_getfield(L, t, name);
	v = lua_toboolean(L, -1);
	lua_pop(L, 1);
	return v;
}

static lua_Integer int_field(lua_State *L, int t, const char *name, lua_Integer otherwise)
{
	lua_Integer v;

	lua_getfield(L, t, name);
	v = luaL_optinteger(L, -1, otherwise);
	lua_pop(L, 1);
	return v;
}

/* A UUID from the value on top: a number (16 bits) or hex digits, as it is written. Its length, or an error. */
static unsigned uuid_at(lua_State *L, int idx, unsigned char out[16])
{
	const char *s;
	unsigned n = 0;
	int hi = -1;

	if (lua_type(L, idx) == LUA_TNUMBER) {
		lua_Integer v = lua_tointeger(L, idx);

		out[0] = (unsigned char)(v >> 8);
		out[1] = (unsigned char)v;
		return 2;
	}
	for (s = luaL_checkstring(L, idx); *s; s++) {
		int v = *s >= '0' && *s <= '9' ? *s - '0' : *s >= 'a' && *s <= 'f' ? *s - 'a' + 10 : *s >= 'A' && *s <= 'F' ? *s - 'A' + 10 : -1;

		if (*s == '-')
			continue;
		if (v < 0 || n == 16)
			return (unsigned)luaL_error(L, "a UUID: 0x180f, \"ff10\", or 32 hex digits");
		if (hi < 0)
			hi = v;
		else {
			out[n++] = (unsigned char)(hi << 4 | v);
			hi = -1;
		}
	}
	if ((n != 2 && n != 16) || hi >= 0)
		return (unsigned)luaL_error(L, "a UUID: 0x180f, \"ff10\", or 32 hex digits");
	return n;
}

static enum bts_transport transport_field(lua_State *L, int t)
{
	static const char *const names[] = { "l2cap", "rfcomm", "gatt", NULL };
	int v;

	lua_getfield(L, t, "transport");
	v = luaL_checkoption(L, -1, "l2cap", names);
	lua_pop(L, 1);
	return (enum bts_transport)(v + 1);
}

/* Call the function REF with N arguments that are on the stack; a failure in it is reported, not raised. */
static int call(lua_State *L, int nargs, int nresults)
{
	if (lua_pcall(L, nargs, nresults, 0) != LUA_OK) {
		fprintf(stderr, "btshare: in a function of the program: %s\n", lua_tostring(L, -1));
		lua_pop(L, 1);
		return -1;
	}
	return 0;
}

static void push_peer(lua_State *L, const struct bts_peer *peer)
{
	lua_pushstring(L, peer->address);
}

/* ---- what the library calls ---- */

static void on_notice(struct bts_item *it, enum bts_item_state state, void *user)
{
	static const char *const names[] = { "pending", "up", "down" };
	struct item *i = user;
	lua_State *L = i->a->L;

	(void)it;
	if (i->fn[0] == LUA_NOREF)
		return;
	lua_rawgeti(L, LUA_REGISTRYINDEX, i->fn[0]);
	lua_pushstring(L, names[state]);
	call(L, 1, 0);
}

static void on_adapter(struct bts *b, enum bts_adapter_state state, void *user)
{
	static const char *const names[] = { "gone", "back", "off", "on" };
	struct adapter *a = user;

	(void)b;
	if (a->on_adapter == LUA_NOREF)
		return;
	lua_rawgeti(a->L, LUA_REGISTRYINDEX, a->on_adapter);
	lua_pushstring(a->L, names[state]);
	call(a->L, 1, 0);
}

static void on_found(struct bts_item *it, const struct bts_found *d, void *user)
{
	struct item *i = user;
	lua_State *L = i->a->L;
	unsigned k;

	(void)it;
	lua_rawgeti(L, LUA_REGISTRYINDEX, i->fn[1]);
	lua_createtable(L, 0, 6);
	lua_pushstring(L, d->address);
	lua_setfield(L, -2, "address");
	lua_pushboolean(L, d->random);
	lua_setfield(L, -2, "random");
	lua_pushinteger(L, d->rssi);
	lua_setfield(L, -2, "rssi");
	lua_pushboolean(L, d->connectable);
	lua_setfield(L, -2, "connectable");
	lua_pushlstring(L, (const char *)d->data, d->data_len);
	lua_setfield(L, -2, "data");
	for (k = 0; k + 1 < d->data_len && d->data[k]; k += d->data[k] + 1u)	/* its name, if it sent one */
		if ((d->data[k + 1] == 0x08 || d->data[k + 1] == 0x09) && k + 1 + d->data[k] <= d->data_len) {
			lua_pushlstring(L, (const char *)d->data + k + 2, d->data[k] - 1u);
			lua_setfield(L, -2, "name");
		}
	call(L, 1, 0);
}

static void on_accepted(struct bts_item *it, int fd, const struct bts_peer *peer, void *user)
{
	struct item *i = user;
	lua_State *L = i->a->L;

	(void)it;
	lua_rawgeti(L, LUA_REGISTRYINDEX, i->fn[1]);
	lua_pushinteger(L, fd);
	push_peer(L, peer);
	if (call(L, 2, 0) < 0)
		close(fd);
}

static int on_allow(struct bts_item *it, const struct bts_peer *peer, void *user)
{
	struct item *i = user;
	lua_State *L = i->a->L;
	int yes = 0;

	(void)it;
	lua_rawgeti(L, LUA_REGISTRYINDEX, i->fn[1]);
	push_peer(L, peer);
	if (call(L, 1, 1) == 0) {
		yes = lua_toboolean(L, -1);
		lua_pop(L, 1);
	}
	return yes;
}

static void on_paired(struct bts_item *it, const struct bts_peer *peer, int ok, void *user)
{
	struct item *i = user;
	lua_State *L = i->a->L;

	(void)it;
	if (i->fn[2] == LUA_NOREF)
		return;
	lua_rawgeti(L, LUA_REGISTRYINDEX, i->fn[2]);
	push_peer(L, peer);
	lua_pushboolean(L, ok);
	call(L, 2, 0);
}

/* A characteristic's functions: read at 3 + 3 * n, write and subscribed after it. */
static int on_read(struct bts_item *it, unsigned chrc, const struct bts_peer *peer, unsigned char *out, void *user)
{
	struct item *i = user;
	lua_State *L = i->a->L;
	const char *s;
	size_t n = 0;
	int r = -1;

	(void)it;
	if (chrc >= MAX_CHRCS || i->fn[3 + 3 * chrc] == LUA_NOREF)
		return -1;
	lua_rawgeti(L, LUA_REGISTRYINDEX, i->fn[3 + 3 * chrc]);
	push_peer(L, peer);
	if (call(L, 1, 1) < 0)
		return -1;
	s = lua_tolstring(L, -1, &n);
	if (s && n <= 512) {
		memcpy(out, s, n);
		r = (int)n;
	}
	lua_pop(L, 1);
	return r;
}

static int on_write(struct bts_item *it, unsigned chrc, const struct bts_peer *peer, const unsigned char *data, unsigned len, void *user)
{
	struct item *i = user;
	lua_State *L = i->a->L;
	int r = 0;

	(void)it;
	if (chrc >= MAX_CHRCS || i->fn[4 + 3 * chrc] == LUA_NOREF)
		return -1;
	lua_rawgeti(L, LUA_REGISTRYINDEX, i->fn[4 + 3 * chrc]);
	push_peer(L, peer);
	lua_pushlstring(L, (const char *)data, len);
	if (call(L, 2, 1) < 0)
		return -1;
	if (lua_isboolean(L, -1) && !lua_toboolean(L, -1))	/* false refuses; nothing, or anything else, accepts */
		r = -1;
	lua_pop(L, 1);
	return r;
}

static void on_subscribed(struct bts_item *it, unsigned chrc, const struct bts_peer *peer, int on, void *user)
{
	struct item *i = user;
	lua_State *L = i->a->L;

	(void)it;
	if (chrc >= MAX_CHRCS || i->fn[5 + 3 * chrc] == LUA_NOREF)
		return;
	lua_rawgeti(L, LUA_REGISTRYINDEX, i->fn[5 + 3 * chrc]);
	push_peer(L, peer);
	lua_pushboolean(L, on);
	call(L, 2, 0);
}

/* ---- items ---- */

static struct adapter *adapter_at(lua_State *L)
{
	struct adapter *a = luaL_checkudata(L, 1, ADAPTER);

	luaL_argcheck(L, a->b, 1, "the adapter was left");
	return a;
}

/* A new item's userdata on the stack, with no functions yet. */
static struct item *item_new(lua_State *L, struct adapter *a)
{
	struct item *i = lua_newuserdatauv(L, sizeof(*i), 0);
	size_t k;

	memset(i, 0, sizeof(*i));
	i->a = a;
	i->self = LUA_NOREF;
	for (k = 0; k < sizeof(i->fn) / sizeof(i->fn[0]); k++)
		i->fn[k] = LUA_NOREF;
	luaL_setmetatable(L, ITEM);
	return i;
}

static void item_forget(lua_State *L, struct item *i)
{
	size_t k;

	for (k = 0; k < sizeof(i->fn) / sizeof(i->fn[0]); k++) {
		luaL_unref(L, LUA_REGISTRYINDEX, i->fn[k]);
		i->fn[k] = LUA_NOREF;
	}
	luaL_unref(L, LUA_REGISTRYINDEX, i->self);
	i->self = LUA_NOREF;
	if (i->it && i->a) {	/* out of its adapter's list */
		struct item **at;

		for (at = &i->a->items; *at && *at != i; at = &(*at)->next)
			;
		if (*at)
			*at = i->next;
	}
	i->it = NULL;
}

/* Add SPEC for the item on top of the stack: the item, or nil and why. */
static int item_add(lua_State *L, struct adapter *a, struct item *i, struct bts_spec *spec)
{
	i->fn[0] = fn_field(L, 2, "state");
	spec->notice = on_notice;
	spec->user = i;
	i->it = bts_add(a->b, spec);
	if (!i->it) {
		int e = errno;

		item_forget(L, i);
		errno = e;
		return fail(L);
	}
	i->a = a;
	i->next = a->items;
	a->items = i;
	lua_pushvalue(L, -1);
	i->self = luaL_ref(L, LUA_REGISTRYINDEX);	/* alive while it is there, also when the program drops it */
	return 1;
}

static int l_advertise(lua_State *L)
{
	struct adapter *a = adapter_at(L);
	struct bts_spec spec = { .kind = BTS_ADVERT };
	unsigned char ad[31];
	const char *s;
	size_t n;
	struct item *i;

	luaL_checktype(L, 2, LUA_TTABLE);
	if (lua_getfield(L, 2, "data") == LUA_TSTRING) {
		spec.advert.data = lua_tolstring(L, -1, &n);
		spec.advert.data_len = (unsigned)n;
	} else {
		lua_getfield(L, 2, "name");
		s = luaL_optlstring(L, -1, "", &n);
		if (n > 26)
			n = 26;
		ad[0] = (unsigned char)(n + 1);
		ad[1] = 0x09;	/* the complete local name */
		memcpy(ad + 2, s, n);
		spec.advert.data = ad;
		spec.advert.data_len = (unsigned)n + 2;
	}
	if (lua_getfield(L, 2, "scan_response") == LUA_TSTRING) {
		spec.advert.scan_rsp = lua_tolstring(L, -1, &n);
		spec.advert.scan_rsp_len = (unsigned)n;
	}
	spec.advert.connectable = bool_field(L, 2, "connectable");
	lua_getfield(L, 2, "discoverable");
	spec.advert.discoverable = lua_isnil(L, -1) ? spec.advert.connectable : lua_toboolean(L, -1);
	spec.advert.min_ms = (unsigned)int_field(L, 2, "min_ms", 0);
	spec.advert.max_ms = (unsigned)int_field(L, 2, "max_ms", spec.advert.min_ms);
	i = item_new(L, a);
	return item_add(L, a, i, &spec);
}

static int l_scan(lua_State *L)
{
	struct adapter *a = adapter_at(L);
	struct bts_spec spec = { .kind = BTS_SCAN };
	unsigned char u[16], rev[16];
	unsigned n, k;
	size_t vl;
	struct item *i;

	luaL_checktype(L, 2, LUA_TTABLE);
	spec.scan.active = bool_field(L, 2, "active");
	spec.scan.repeat_ms = (unsigned)int_field(L, 2, "repeat_ms", 0);
	if (lua_getfield(L, 2, "uuid") != LUA_TNIL) {	/* a service: on air its last byte comes first */
		n = uuid_at(L, -1, u);
		for (k = 0; k < n; k++)
			rev[k] = u[n - 1 - k];
		spec.scan.ad_type = n == 16 ? 0x07 : 0x03;
		spec.scan.value = rev;
		spec.scan.value_len = n;
	} else if (lua_getfield(L, 2, "value") == LUA_TSTRING) {
		spec.scan.value = lua_tolstring(L, -1, &vl);
		spec.scan.value_len = (unsigned)vl;
		spec.scan.ad_type = (unsigned char)int_field(L, 2, "ad_type", 0);
	}
	spec.scan.found = on_found;
	i = item_new(L, a);
	i->fn[1] = fn_field(L, 2, "found");
	luaL_argcheck(L, i->fn[1] != LUA_NOREF, 2, "found: a function");
	return item_add(L, a, i, &spec);
}

static int l_listen(lua_State *L)
{
	struct adapter *a = adapter_at(L);
	struct bts_spec spec = { .kind = BTS_LISTEN };
	unsigned char u[16];
	struct item *i;

	luaL_checktype(L, 2, LUA_TTABLE);
	spec.listen.transport = transport_field(L, 2);
	spec.listen.number = (unsigned)int_field(L, 2, "number", 0);
	spec.listen.security = bool_field(L, 2, "encrypted") ? BTS_SEC_ENCRYPTED : BTS_SEC_NONE;
	spec.listen.accepted = on_accepted;
	if (lua_getfield(L, 2, "service_uuid") != LUA_TNIL) {
		spec.listen.service_uuid_len = uuid_at(L, -1, u);
		spec.listen.service_uuid = u;
		lua_getfield(L, 2, "service_name");
		spec.listen.service_name = lua_tostring(L, -1);
	}
	i = item_new(L, a);
	i->transport = spec.listen.transport;
	i->fn[1] = fn_field(L, 2, "accepted");
	luaL_argcheck(L, i->fn[1] != LUA_NOREF, 2, "accepted: a function");
	return item_add(L, a, i, &spec);
}

static int l_pairing_window(lua_State *L)
{
	struct adapter *a = adapter_at(L);
	struct bts_spec spec = { .kind = BTS_PAIRING };
	struct item *i;

	luaL_checktype(L, 2, LUA_TTABLE);
	spec.pairing.seconds = (unsigned)int_field(L, 2, "seconds", 0);
	i = item_new(L, a);
	i->fn[1] = fn_field(L, 2, "allow");
	i->fn[2] = fn_field(L, 2, "paired");
	spec.pairing.allow = i->fn[1] != LUA_NOREF ? on_allow : NULL;
	spec.pairing.paired = on_paired;
	return item_add(L, a, i, &spec);
}

static int l_gatt_service(lua_State *L)
{
	struct adapter *a = adapter_at(L);
	struct bts_spec spec = { .kind = BTS_GATT_SERVICE };
	struct bts_chrc chrcs[MAX_CHRCS];
	unsigned char su[16], cu[MAX_CHRCS][16];
	struct item *i;
	lua_Integer n, k;
	int top;

	luaL_checktype(L, 2, LUA_TTABLE);
	lua_getfield(L, 2, "uuid");
	spec.gatt.uuid_len = uuid_at(L, -1, su);
	spec.gatt.uuid = su;
	luaL_argcheck(L, lua_getfield(L, 2, "characteristics") == LUA_TTABLE, 2, "characteristics: a list");
	top = lua_gettop(L);
	n = luaL_len(L, top);
	luaL_argcheck(L, n <= MAX_CHRCS, 2, "at most 8 characteristics");
	i = item_new(L, a);
	for (k = 0; k < n; k++) {
		int c;

		lua_geti(L, top, k + 1);
		c = lua_gettop(L);
		luaL_argcheck(L, lua_istable(L, c), 2, "a characteristic: a table");
		lua_getfield(L, c, "uuid");
		chrcs[k].uuid_len = uuid_at(L, -1, cu[k]);
		chrcs[k].uuid = cu[k];
		lua_pop(L, 1);
		i->fn[3 + 3 * k] = fn_field(L, c, "read");
		i->fn[4 + 3 * k] = fn_field(L, c, "write");
		i->fn[5 + 3 * k] = fn_field(L, c, "subscribed");
		chrcs[k].properties = (i->fn[3 + 3 * k] != LUA_NOREF ? BTS_CHRC_READ : 0) | (i->fn[4 + 3 * k] != LUA_NOREF ? BTS_CHRC_WRITE : 0) |
				      (bool_field(L, c, "notify") ? BTS_CHRC_NOTIFY : 0);
		chrcs[k].encrypted = bool_field(L, c, "encrypted");
		lua_pop(L, 1);
	}
	spec.gatt.chrcs = chrcs;
	spec.gatt.n_chrcs = (unsigned)n;
	spec.gatt.read = on_read;
	spec.gatt.write = on_write;
	spec.gatt.subscribed = on_subscribed;
	return item_add(L, a, i, &spec);
}

static struct item *item_at(lua_State *L)
{
	return luaL_checkudata(L, 1, ITEM);
}

static int l_item_remove(lua_State *L)
{
	struct item *i = item_at(L);

	if (i->it) {
		bts_remove(i->it);
		item_forget(L, i);
	}
	return 0;
}

static int l_item_state(lua_State *L)
{
	static const char *const names[] = { "pending", "up", "down" };
	struct item *i = item_at(L);

	lua_pushstring(L, i->it ? names[bts_state(i->it)] : "removed");
	return 1;
}

static int l_item_number(lua_State *L)
{
	struct item *i = item_at(L);

	lua_pushinteger(L, i->it ? bts_number(i->it) : 0);
	return 1;
}

static int l_item_notify(lua_State *L)
{
	struct item *i = item_at(L);
	size_t n;
	const char *data = luaL_checklstring(L, 3, &n);

	luaL_argcheck(L, i->it, 1, "the item was removed");
	if (bts_notify(i->it, (unsigned)luaL_checkinteger(L, 2) - 1, data, (unsigned)n) < 0)	/* Lua counts from 1 */
		return fail(L);
	lua_pushboolean(L, 1);
	return 1;
}

/* ---- connections ---- */

struct pending {
	struct adapter *a;
	int fn;
};

static void on_done(struct bts *b, int fd, void *user)
{
	struct pending *p = user;
	lua_State *L = p->a->L;
	int e = errno;

	(void)b;
	lua_rawgeti(L, LUA_REGISTRYINDEX, p->fn);
	luaL_unref(L, LUA_REGISTRYINDEX, p->fn);
	free(p);
	if (fd >= 0) {
		lua_pushinteger(L, fd);
		if (call(L, 1, 0) < 0)
			close(fd);
		return;
	}
	lua_pushnil(L);
	lua_pushstring(L, bts_why());
	lua_pushinteger(L, e);
	call(L, 3, 0);
}

static int l_connect(lua_State *L)
{
	struct adapter *a = adapter_at(L);
	struct bts_target t = { 0 };
	struct pending *p;

	luaL_checktype(L, 2, LUA_TTABLE);
	lua_getfield(L, 2, "address");
	t.address = luaL_checkstring(L, -1);
	t.random = bool_field(L, 2, "random");
	t.transport = transport_field(L, 2);
	t.number = (unsigned)int_field(L, 2, "number", 0);
	t.security = bool_field(L, 2, "encrypted") ? BTS_SEC_ENCRYPTED : BTS_SEC_NONE;
	t.pair = bool_field(L, 2, "pair");
	p = malloc(sizeof(*p));
	if (!p)
		return luaL_error(L, "out of memory");
	p->a = a;
	p->fn = fn_field(L, 2, "done");
	if (p->fn == LUA_NOREF) {
		free(p);
		return luaL_argerror(L, 2, "done: a function");
	}
	t.done = on_done;
	t.user = p;
	if (bts_connect(a->b, &t) < 0) {
		int e = errno;

		luaL_unref(L, LUA_REGISTRYINDEX, p->fn);
		free(p);
		errno = e;
		return fail(L);
	}
	lua_pushboolean(L, 1);
	return 1;
}

static int l_forget(lua_State *L)
{
	struct adapter *a = adapter_at(L);

	if (bts_forget(a->b, luaL_checkstring(L, 2)) < 0)
		return fail(L);
	lua_pushboolean(L, 1);
	return 1;
}

/* bt:disconnect(fd): close a channel that this adapter gave, and end the library's record of it. */
static int l_disconnect(lua_State *L)
{
	struct adapter *a = adapter_at(L);

	bts_disconnect(a->b, (int)luaL_checkinteger(L, 2));
	return 0;
}

/* ---- a GATT client ---- */

static const char not_there[] = "the GATT connection is not there";

/* The library is done with it, or will say no more about it: let go of what was kept for it. */
static void client_forget(lua_State *L, struct client *c)
{
	struct client **at;

	for (at = &c->a->clients; *at && *at != c; at = &(*at)->next)
		;
	if (*at)
		*at = c->next;
	c->next = NULL;
	c->g = NULL;
	luaL_unref(L, LUA_REGISTRYINDEX, c->done);
	luaL_unref(L, LUA_REGISTRYINDEX, c->notified);
	luaL_unref(L, LUA_REGISTRYINDEX, c->disconnected);
	c->done = c->notified = c->disconnected = LUA_NOREF;
	luaL_unref(L, LUA_REGISTRYINDEX, c->self);	/* last: the userdata may go once nothing else holds it */
	c->self = LUA_NOREF;
}

/* A UUID as people write it: all 128 bits, in lower case. */
static void push_uuid(lua_State *L, const unsigned char *u, unsigned len)
{
	char s[40];

	if (len == 2)
		snprintf(s, sizeof(s), "0000%02x%02x-0000-1000-8000-00805f9b34fb", u[0], u[1]);
	else
		snprintf(s, sizeof(s), "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x", u[0], u[1], u[2], u[3], u[4], u[5],
			 u[6], u[7], u[8], u[9], u[10], u[11], u[12], u[13], u[14], u[15]);
	lua_pushstring(L, s);
}

/* What the device has, as two lists, kept with the client's userdata at UD. */
static void client_tables(lua_State *L, int ud, const struct bts_gattc *g)
{
	static const struct { unsigned bit; const char *name; } props[] = {
		{ 0x02, "read" }, { 0x04, "write_without_response" }, { 0x08, "write" }, { 0x10, "notify" }, { 0x20, "indicate" },
	};
	const struct bts_gattc_chrc *chrcs;
	const struct bts_gattc_desc *descs;
	unsigned n, k;
	size_t p;

	ud = lua_absindex(L, ud);
	n = bts_gattc_table(g, &chrcs);
	lua_createtable(L, (int)n, 0);
	for (k = 0; k < n; k++) {
		lua_createtable(L, 0, 5);
		lua_pushinteger(L, chrcs[k].handle);
		lua_setfield(L, -2, "handle");
		push_uuid(L, chrcs[k].uuid, chrcs[k].uuid_len);
		lua_setfield(L, -2, "uuid");
		push_uuid(L, chrcs[k].service, chrcs[k].service_len);
		lua_setfield(L, -2, "service_uuid");
		lua_pushinteger(L, chrcs[k].service_handle);
		lua_setfield(L, -2, "service_handle");
		lua_createtable(L, 0, 3);
		for (p = 0; p < sizeof(props) / sizeof(props[0]); p++)
			if (chrcs[k].properties & props[p].bit) {
				lua_pushboolean(L, 1);
				lua_setfield(L, -2, props[p].name);
			}
		lua_setfield(L, -2, "properties");
		lua_seti(L, -2, k + 1);
	}
	lua_setiuservalue(L, ud, 1);
	n = bts_gattc_descriptors(g, &descs);
	lua_createtable(L, (int)n, 0);
	for (k = 0; k < n; k++) {
		lua_createtable(L, 0, 3);
		lua_pushinteger(L, descs[k].handle);
		lua_setfield(L, -2, "handle");
		lua_pushinteger(L, descs[k].characteristic);
		lua_setfield(L, -2, "characteristic_handle");
		push_uuid(L, descs[k].uuid, descs[k].uuid_len);
		lua_setfield(L, -2, "uuid");
		lua_seti(L, -2, k + 1);
	}
	lua_setiuservalue(L, ud, 2);
}

static void on_gatt_connected(struct bts *b, struct bts_gattc *g, void *user)
{
	struct client *c = user;
	lua_State *L = c->a->L;
	int e = errno;

	(void)b;
	lua_rawgeti(L, LUA_REGISTRYINDEX, c->done);
	luaL_unref(L, LUA_REGISTRYINDEX, c->done);
	c->done = LUA_NOREF;
	if (!g) {	/* the library has freed its client when this returns */
		lua_pushnil(L);
		lua_pushstring(L, bts_why());
		lua_pushinteger(L, e);
		client_forget(L, c);
		call(L, 3, 0);
		return;
	}
	c->g = g;
	c->mtu = bts_gattc_mtu(g);
	lua_rawgeti(L, LUA_REGISTRYINDEX, c->self);
	client_tables(L, -1, g);
	lua_pushvalue(L, -1);
	lua_insert(L, -3);	/* a copy under the function: the userdata is there until the check below */
	if (call(L, 1, 0) < 0 && c->g) {	/* nobody may have it now: no connection that the program cannot close */
		bts_gattc_close(c->g);
		client_forget(L, c);
	}
	lua_pop(L, 1);
}

static void on_gatt_disconnected(struct bts_gattc *g, void *user)
{
	struct client *c = user;
	lua_State *L = c->a->L;
	int has = c->disconnected != LUA_NOREF;

	(void)g;
	if (has)
		lua_rawgeti(L, LUA_REGISTRYINDEX, c->disconnected);
	client_forget(L, c);	/* the library frees its client when this returns; C is not used below */
	if (has)
		call(L, 0, 0);
}

static void on_gatt_notified(struct bts_gattc *g, unsigned handle, const unsigned char *data, unsigned len, void *user)
{
	struct client *c = user;
	lua_State *L = c->a->L;

	(void)g;
	if (c->notified == LUA_NOREF)
		return;
	lua_rawgeti(L, LUA_REGISTRYINDEX, c->notified);
	lua_pushinteger(L, handle);
	lua_pushlstring(L, (const char *)data, len);
	call(L, 2, 0);	/* it may have closed the client: C is not used after it */
}

/* The request's function on the stack, and the request gone. */
static lua_State *request_end(struct request *r)
{
	lua_State *L = r->a->L;

	lua_rawgeti(L, LUA_REGISTRYINDEX, r->fn);
	luaL_unref(L, LUA_REGISTRYINDEX, r->fn);
	free(r);
	return L;
}

static void on_gatt_read(struct bts_gattc *g, int status, const unsigned char *data, unsigned len, void *user)
{
	lua_State *L = request_end(user);

	(void)g;
	if (status == 0)
		lua_pushlstring(L, (const char *)data, len);
	else
		lua_pushnil(L);
	lua_pushinteger(L, status);
	call(L, 2, 0);
}

static void on_gatt_answer(struct bts_gattc *g, int status, void *user)
{
	lua_State *L = request_end(user);

	(void)g;
	lua_pushinteger(L, status);
	call(L, 1, 0);
}

/* bt:gatt_connect { address=, done=, random=, encrypted=, pair=, notified=, disconnected= } */
static int l_gatt_connect(lua_State *L)
{
	struct adapter *a = adapter_at(L);
	struct bts_gatt_target t = { 0 };
	struct client *c;

	luaL_checktype(L, 2, LUA_TTABLE);
	lua_getfield(L, 2, "address");
	t.address = luaL_checkstring(L, -1);
	luaL_argcheck(L, lua_getfield(L, 2, "done") == LUA_TFUNCTION, 2, "done: a function");
	t.random = bool_field(L, 2, "random");
	t.security = bool_field(L, 2, "encrypted") ? BTS_SEC_ENCRYPTED : BTS_SEC_NONE;
	t.pair = bool_field(L, 2, "pair");
	t.connected = on_gatt_connected;
	t.disconnected = on_gatt_disconnected;
	t.notified = on_gatt_notified;
	c = lua_newuserdatauv(L, sizeof(*c), 2);	/* the user values: its characteristics, its descriptors */
	memset(c, 0, sizeof(*c));
	c->a = a;
	c->done = c->notified = c->disconnected = c->self = LUA_NOREF;
	c->mtu = 23;
	luaL_setmetatable(L, GATTC);
	c->done = fn_field(L, 2, "done");
	c->notified = fn_field(L, 2, "notified");
	c->disconnected = fn_field(L, 2, "disconnected");
	lua_pushvalue(L, -1);
	c->self = luaL_ref(L, LUA_REGISTRYINDEX);	/* alive until the connection has ended, whatever the program keeps */
	c->next = a->clients;
	a->clients = c;
	t.user = c;
	if (bts_gatt_connect(a->b, &t) < 0) {
		int e = errno;

		client_forget(L, c);
		errno = e;
		return fail(L);
	}
	lua_pushboolean(L, 1);
	return 1;
}

static struct client *client_at(lua_State *L)
{
	return luaL_checkudata(L, 1, GATTC);
}

/* A call on a client whose connection has gone or was closed: nil, why, and the errno. */
static int gone(lua_State *L)
{
	lua_pushnil(L);
	lua_pushstring(L, not_there);
	lua_pushinteger(L, ENOTCONN);
	return 3;
}

static unsigned handle_at(lua_State *L, int idx)
{
	lua_Integer h = luaL_checkinteger(L, idx);

	luaL_argcheck(L, h >= 1 && h <= 0xffff, idx, "a handle: 1 to 0xffff");
	return (unsigned)h;
}

/* The function at IDX as a request that waits for its answer. */
static struct request *request_new(lua_State *L, struct client *c, int idx)
{
	struct request *r = malloc(sizeof(*r));

	if (!r) {
		luaL_error(L, "out of memory");
		return NULL;
	}
	r->a = c->a;
	lua_pushvalue(L, idx);
	r->fn = luaL_ref(L, LUA_REGISTRYINDEX);
	return r;
}

/* The request was not taken: nil, why, and the errno. */
static int request_failed(lua_State *L, struct request *r)
{
	int e = errno;

	if (r) {
		luaL_unref(L, LUA_REGISTRYINDEX, r->fn);
		free(r);
	}
	errno = e;
	return fail(L);
}

static int l_gattc_characteristics(lua_State *L)
{
	client_at(L);
	lua_getiuservalue(L, 1, 1);
	return 1;
}

static int l_gattc_descriptors(lua_State *L)
{
	client_at(L);
	lua_getiuservalue(L, 1, 2);
	return 1;
}

static int l_gattc_mtu(lua_State *L)
{
	lua_pushinteger(L, client_at(L)->mtu);
	return 1;
}

static int l_gattc_connected(lua_State *L)
{
	lua_pushboolean(L, client_at(L)->g != NULL);
	return 1;
}

/* client:read(handle, fn): fn(data, status) */
static int l_gattc_read(lua_State *L)
{
	struct client *c = client_at(L);
	unsigned handle = handle_at(L, 2);
	struct request *r;

	luaL_checktype(L, 3, LUA_TFUNCTION);
	if (!c->g)
		return gone(L);
	r = request_new(L, c, 3);
	if (bts_gattc_read(c->g, handle, on_gatt_read, r) < 0)
		return request_failed(L, r);
	lua_pushboolean(L, 1);
	return 1;
}

/* client:write(handle, data [, with_answer [, fn]]): fn(status) */
static int l_gattc_write(lua_State *L)
{
	struct client *c = client_at(L);
	unsigned handle = handle_at(L, 2);
	size_t n;
	const char *data = luaL_checklstring(L, 3, &n);
	int with_answer = lua_isnoneornil(L, 4) ? 1 : lua_toboolean(L, 4);
	struct request *r = NULL;

	if (!lua_isnoneornil(L, 5))
		luaL_checktype(L, 5, LUA_TFUNCTION);
	if (!c->g)
		return gone(L);
	if (!lua_isnoneornil(L, 5))
		r = request_new(L, c, 5);
	if (bts_gattc_write(c->g, handle, data, n > 513 ? 513u : (unsigned)n, with_answer, r ? on_gatt_answer : NULL, r) < 0)
		return request_failed(L, r);
	lua_pushboolean(L, 1);
	return 1;
}

/* client:subscribe(handle [, on [, fn]]): fn(status) */
static int l_gattc_subscribe(lua_State *L)
{
	struct client *c = client_at(L);
	unsigned handle = handle_at(L, 2);
	int on = lua_isnoneornil(L, 3) ? 1 : lua_toboolean(L, 3);
	struct request *r = NULL;

	if (!lua_isnoneornil(L, 4))
		luaL_checktype(L, 4, LUA_TFUNCTION);
	if (!c->g)
		return gone(L);
	if (!lua_isnoneornil(L, 4))
		r = request_new(L, c, 4);
	if (bts_gattc_subscribe(c->g, handle, on, r ? on_gatt_answer : NULL, r) < 0)
		return request_failed(L, r);
	lua_pushboolean(L, 1);
	return 1;
}

static int l_gattc_close(lua_State *L)
{
	struct client *c = client_at(L);

	if (c->g) {
		bts_gattc_close(c->g);	/* the library says no more about it, but for the answers still waited for */
		client_forget(L, c);
	}
	return 0;
}

/* ---- the adapter ---- */

static int l_join(lua_State *L)
{
	static const struct bts_events events = { .adapter = on_adapter };
	struct bts_config c = { .events = &events };
	struct adapter *a;

	luaL_checktype(L, 1, LUA_TTABLE);
	lua_getfield(L, 1, "name");
	c.name = luaL_checkstring(L, -1);
	lua_getfield(L, 1, "adapter");
	c.adapter = lua_tostring(L, -1);
	lua_getfield(L, 1, "run_dir");
	c.run_dir = lua_tostring(L, -1);
	lua_getfield(L, 1, "key_dir");
	c.key_dir = lua_tostring(L, -1);
	a = lua_newuserdatauv(L, sizeof(*a), 0);
	memset(a, 0, sizeof(*a));
	a->on_adapter = a->self = LUA_NOREF;
	luaL_setmetatable(L, ADAPTER);
	lua_rawgeti(L, LUA_REGISTRYINDEX, LUA_RIDX_MAINTHREAD);
	a->L = lua_tothread(L, -1);
	lua_pop(L, 1);
	c.user = a;
	a->b = bts_join(&c);
	if (!a->b)
		return fail(L);
	a->on_adapter = fn_field(L, 1, "on_adapter");
	lua_pushvalue(L, -1);
	a->self = luaL_ref(L, LUA_REGISTRYINDEX);
	return 1;
}

static int l_leave(lua_State *L)
{
	struct adapter *a = luaL_checkudata(L, 1, ADAPTER);

	if (a->b) {
		struct bts *b = a->b;
		struct client *c;

		/* the library's GATT clients go with it: a function that it calls on the way must find none to use */
		for (c = a->clients; c; c = c->next)
			c->g = NULL;
		a->b = NULL;
		bts_leave(b);	/* the items go with it: the library's part of each is gone, and theirs is let go */
		while (a->items)
			item_forget(L, a->items);
		while (a->clients)
			client_forget(L, a->clients);
		luaL_unref(L, LUA_REGISTRYINDEX, a->on_adapter);
		luaL_unref(L, LUA_REGISTRYINDEX, a->self);
		a->on_adapter = a->self = LUA_NOREF;
	}
	return 0;
}

static int l_fd(lua_State *L)
{
	lua_pushinteger(L, bts_fd(adapter_at(L)->b));
	return 1;
}

static int l_dispatch(lua_State *L)
{
	struct adapter *a = adapter_at(L);

	lua_pushboolean(L, bts_dispatch(a->b) == 0);
	return 1;
}

/* bt:run(seconds [, until]): dispatch for that long, or until the function says so. */
static int l_run(lua_State *L)
{
	struct adapter *a = adapter_at(L);
	lua_Number secs = luaL_optnumber(L, 2, -1);
	int64_t end = secs < 0 ? 0 : now_ms() + (int64_t)(secs * 1000), left;
	int until = lua_isfunction(L, 3);

	for (;;) {
		struct pollfd p = { .events = POLLIN };

		if (!a->b)	/* left from one of the program's functions */
			break;
		if (until) {
			lua_pushvalue(L, 3);
			lua_call(L, 0, 1);
			if (lua_toboolean(L, -1))
				break;
			lua_pop(L, 1);
		}
		left = end ? end - now_ms() : 200;
		if (end && left <= 0)
			break;
		p.fd = bts_fd(a->b);
		if (poll(&p, 1, (int)(until && left > 200 ? 200 : left)) > 0)
			bts_dispatch(a->b);
	}
	return 0;
}

static int l_info(lua_State *L)
{
	struct adapter *a = adapter_at(L);

	lua_createtable(L, 0, 3);
	lua_pushstring(L, bts_adapter(a->b));
	lua_setfield(L, -2, "address");
	lua_pushinteger(L, bts_index(a->b));
	lua_setfield(L, -2, "index");
	lua_pushinteger(L, bts_keys(a->b));
	lua_setfield(L, -2, "keys");
	return 1;
}

/* ---- channels: Lua has no sockets ---- */

/* btshare.read(fd [, seconds]): what has come, "" when the other side has closed, nil when nothing came in time. */
static int l_read(lua_State *L)
{
	struct pollfd p = { .fd = (int)luaL_checkinteger(L, 1), .events = POLLIN };
	lua_Number secs = luaL_optnumber(L, 2, 0);
	char buf[2048];
	ssize_t n;

	if (poll(&p, 1, (int)(secs * 1000)) <= 0) {
		lua_pushnil(L);
		return 1;
	}
	n = read(p.fd, buf, sizeof(buf));
	if (n < 0) {
		lua_pushnil(L);
		lua_pushstring(L, strerror(errno));
		return 2;
	}
	lua_pushlstring(L, buf, (size_t)n);
	return 1;
}

static int l_write(lua_State *L)
{
	struct pollfd p = { .fd = (int)luaL_checkinteger(L, 1), .events = POLLOUT };
	size_t n;
	const char *s = luaL_checklstring(L, 2, &n);
	int tries;

	/* a channel that has just opened can refuse a write for a moment: wait for it */
	for (tries = 0; tries < 50; tries++) {
		ssize_t w = write(p.fd, s, n);

		if (w >= 0) {
			lua_pushinteger(L, w);
			return 1;
		}
		if (errno != EAGAIN)
			break;
		poll(&p, 1, 100);
		usleep(20000);
	}
	lua_pushnil(L);
	lua_pushstring(L, strerror(errno));
	return 2;
}

static int l_close(lua_State *L)
{
	close((int)luaL_checkinteger(L, 1));
	return 0;
}

static const luaL_Reg adapter_methods[] = {
	{ "advertise", l_advertise }, { "scan", l_scan }, { "listen", l_listen }, { "pairing_window", l_pairing_window },
	{ "gatt_service", l_gatt_service }, { "connect", l_connect }, { "gatt_connect", l_gatt_connect }, { "forget", l_forget }, { "disconnect", l_disconnect }, { "leave", l_leave },
	{ "fd", l_fd }, { "dispatch", l_dispatch }, { "run", l_run }, { "info", l_info }, { "__gc", l_leave }, { "__close", l_leave },
	{ NULL, NULL },
};

static const luaL_Reg item_methods[] = {
	{ "remove", l_item_remove }, { "state", l_item_state }, { "number", l_item_number }, { "notify", l_item_notify }, { NULL, NULL },
};

static const luaL_Reg client_methods[] = {
	{ "characteristics", l_gattc_characteristics }, { "descriptors", l_gattc_descriptors }, { "mtu", l_gattc_mtu },
	{ "connected", l_gattc_connected }, { "read", l_gattc_read }, { "write", l_gattc_write }, { "subscribe", l_gattc_subscribe },
	{ "close", l_gattc_close }, { NULL, NULL },
};

static const luaL_Reg functions[] = {
	{ "join", l_join }, { "read", l_read }, { "write", l_write }, { "close", l_close }, { NULL, NULL },
};

BTS_API int luaopen_btshare(lua_State *L)
{
	luaL_newmetatable(L, ADAPTER);
	lua_pushvalue(L, -1);
	lua_setfield(L, -2, "__index");
	luaL_setfuncs(L, adapter_methods, 0);
	luaL_newmetatable(L, ITEM);
	lua_pushvalue(L, -1);
	lua_setfield(L, -2, "__index");
	luaL_setfuncs(L, item_methods, 0);
	luaL_newmetatable(L, GATTC);
	lua_pushvalue(L, -1);
	lua_setfield(L, -2, "__index");
	luaL_setfuncs(L, client_methods, 0);
	luaL_newlib(L, functions);
	lua_pushinteger(L, bts_abi());
	lua_setfield(L, -2, "abi");
	return 1;
}
