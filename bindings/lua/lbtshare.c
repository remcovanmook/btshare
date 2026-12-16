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
#define MAX_CHRCS	8

struct adapter {
	struct bts *b;
	lua_State *L;	/* the main thread: where the program's functions are called */
	int on_adapter;	/* a function in the registry, or LUA_NOREF */
	int self;	/* this userdata, while joined: an adapter with items stays alive */
};

struct item {
	struct bts_item *it;
	struct adapter *a;
	int fn[3 + 3 * MAX_CHRCS];	/* the program's functions for it, in the registry */
	int self;			/* this userdata, while the item is there */
	int transport;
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

static long now_ms(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1000L + t.tv_nsec / 1000000L;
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
		bts_leave(a->b);	/* the items go with it; their userdata stay until the program lets go */
		a->b = NULL;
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
	long end = secs < 0 ? 0 : now_ms() + (long)(secs * 1000), left;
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
	{ "gatt_service", l_gatt_service }, { "connect", l_connect }, { "forget", l_forget }, { "leave", l_leave },
	{ "fd", l_fd }, { "dispatch", l_dispatch }, { "run", l_run }, { "info", l_info }, { "__gc", l_leave }, { "__close", l_leave },
	{ NULL, NULL },
};

static const luaL_Reg item_methods[] = {
	{ "remove", l_item_remove }, { "state", l_item_state }, { "number", l_item_number }, { "notify", l_item_notify }, { NULL, NULL },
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
	luaL_newlib(L, functions);
	lua_pushinteger(L, bts_abi());
	lua_setfield(L, -2, "abi");
	return 1;
}
