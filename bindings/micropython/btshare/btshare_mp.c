// SPDX-License-Identifier: BSD-2-Clause
/*
 * btshare for MicroPython: a C module for the ports of MicroPython that run on Linux.
 *
 *   import btshare
 *   a = btshare.join("name", "hci0")
 *   a.advertise(data, connectable=True)
 *   while True:
 *       poller.poll()          # on a.fd()
 *       a.dispatch()           # the functions given to scan(), gatt() and the rest are called from here
 *
 * The library keeps what it is given as plain pointers, which MicroPython's collector does not
 * see inside the library. So every adapter is in a list that the collector knows, and an adapter
 * has a list of its items and clients, each of which has its functions.
 */
#include <errno.h>
#include <string.h>
#include <unistd.h>

#include "py/mperrno.h"
#include "py/obj.h"
#include "py/objlist.h"
#include "py/runtime.h"

#include "btshare.h"

MP_REGISTER_ROOT_POINTER(mp_obj_t btshare_adapters);

typedef struct {
    mp_obj_base_t base;
    struct bts *b;
    mp_obj_t keep;      /* a list: the items, the clients, and the functions of calls under way */
} adapter_t;

typedef struct {
    mp_obj_base_t base;
    adapter_t *adapter;
    struct bts_item *item;
    mp_obj_t fn[3];     /* found | accepted | paired | read, write, subscribed */
} item_t;

typedef struct {
    mp_obj_base_t base;
    adapter_t *adapter;
    struct bts_gattc *g;
    mp_obj_t connected, notified, disconnected;
} client_t;

/*
 * A call that waits for its answer: the client, and the function to tell. It is kept in the
 * adapter's list until the library has called back, not in the client: a client that is closed
 * still has its waiting calls answered, with -1, from the next dispatch, and the collector must
 * not have freed them by then.
 */
typedef struct {
    mp_obj_base_t base;
    client_t *client;
    mp_obj_t fn;
} call_t;

static const mp_obj_type_t adapter_type, item_type, client_type, call_type;

static NORETURN void fail(void) {
    mp_raise_msg_varg(&mp_type_OSError, MP_ERROR_TEXT("%s"), bts_why());
}

/* Call a function of the program's. What it raises is printed: the library's loop goes on. */
static mp_obj_t call(mp_obj_t fn, size_t n, const mp_obj_t *args) {
    nlr_buf_t nlr;
    mp_obj_t r = mp_const_none;

    if (fn == mp_const_none || fn == MP_OBJ_NULL) {
        return mp_const_none;
    }
    if (nlr_push(&nlr) == 0) {
        r = mp_call_function_n_kw(fn, n, 0, args);
        nlr_pop();
    } else {
        mp_obj_print_exception(&mp_plat_print, MP_OBJ_FROM_PTR(nlr.ret_val));
    }
    return r;
}

static mp_obj_t address_of(const struct bts_peer *peer) {
    return peer ? mp_obj_new_str(peer->address, strlen(peer->address)) : mp_const_none;
}

static void keep(adapter_t *a, mp_obj_t o) {
    mp_obj_list_append(a->keep, o);
}

static void unkeep(mp_obj_t list, mp_obj_t o) {
    size_t n;
    mp_obj_t *items;

    mp_obj_list_get(list, &n, &items);
    for (size_t i = 0; i < n; i++) {
        if (items[i] == o) {
            mp_obj_list_remove(list, o);
            return;
        }
    }
}

static adapter_t *adapter_of(mp_obj_t self_in) {
    adapter_t *a = MP_OBJ_TO_PTR(self_in);

    if (!a->b) {
        mp_raise_msg(&mp_type_OSError, MP_ERROR_TEXT("the adapter was left"));
    }
    return a;
}

/* ---- the module's functions ---- */

static mp_obj_t mod_join(size_t n_args, const mp_obj_t *args) {
    struct bts_config c = { .name = mp_obj_str_get_str(args[0]) };
    adapter_t *a;

    if (n_args > 1 && args[1] != mp_const_none) {
        c.adapter = mp_obj_str_get_str(args[1]);
    }
    a = mp_obj_malloc(adapter_t, &adapter_type);
    a->keep = mp_obj_new_list(0, NULL);
    a->b = bts_join(&c);
    if (!a->b) {
        fail();
    }
    if (MP_STATE_VM(btshare_adapters) == MP_OBJ_NULL) {
        MP_STATE_VM(btshare_adapters) = mp_obj_new_list(0, NULL);
    }
    mp_obj_list_append(MP_STATE_VM(btshare_adapters), MP_OBJ_FROM_PTR(a));
    return MP_OBJ_FROM_PTR(a);
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(mod_join_obj, 1, 2, mod_join);

/* A channel is a file descriptor of the kernel's: these read, write and close one. */
static mp_obj_t mod_read(mp_obj_t fd_in, mp_obj_t n_in) {
    mp_int_t n = mp_obj_get_int(n_in);
    vstr_t v;
    ssize_t got;

    if (n < 0 || n > 65536) {
        mp_raise_ValueError(MP_ERROR_TEXT("how many bytes: 0 to 65536"));
    }
    vstr_init_len(&v, (size_t)n);
    got = read(mp_obj_get_int(fd_in), v.buf, (size_t)n);
    if (got < 0) {
        int e = errno;

        vstr_clear(&v);
        if (e == EAGAIN) {
            return mp_const_none;   /* nothing now: the channel does not block */
        }
        mp_raise_OSError(e);
    }
    v.len = (size_t)got;
    return mp_obj_new_bytes_from_vstr(&v);
}
static MP_DEFINE_CONST_FUN_OBJ_2(mod_read_obj, mod_read);

static mp_obj_t mod_write(mp_obj_t fd_in, mp_obj_t data_in) {
    mp_buffer_info_t buf;
    ssize_t n;

    mp_get_buffer_raise(data_in, &buf, MP_BUFFER_READ);
    n = write(mp_obj_get_int(fd_in), buf.buf, buf.len);
    if (n < 0) {
        if (errno == EAGAIN) {
            return MP_OBJ_NEW_SMALL_INT(0);
        }
        mp_raise_OSError(errno);
    }
    return mp_obj_new_int(n);
}
static MP_DEFINE_CONST_FUN_OBJ_2(mod_write_obj, mod_write);

/* ---- an adapter ---- */

static mp_obj_t adapter_fd(mp_obj_t self_in) {
    return mp_obj_new_int(bts_fd(adapter_of(self_in)->b));
}
static MP_DEFINE_CONST_FUN_OBJ_1(adapter_fd_obj, adapter_fd);

static mp_obj_t adapter_dispatch(mp_obj_t self_in) {
    if (bts_dispatch(adapter_of(self_in)->b) < 0) {
        mp_raise_msg(&mp_type_OSError, MP_ERROR_TEXT("the adapter's management socket failed"));
    }
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_1(adapter_dispatch_obj, adapter_dispatch);

static mp_obj_t adapter_address(mp_obj_t self_in) {
    const char *s = bts_adapter(adapter_of(self_in)->b);

    return mp_obj_new_str(s, strlen(s));
}
static MP_DEFINE_CONST_FUN_OBJ_1(adapter_address_obj, adapter_address);

static mp_obj_t adapter_leave(mp_obj_t self_in) {
    adapter_t *a = MP_OBJ_TO_PTR(self_in);
    size_t n;
    mp_obj_t *items;

    if (!a->b) {
        return mp_const_none;
    }
    /* the items and clients go with the adapter: nothing of the library's is theirs afterwards */
    mp_obj_list_get(a->keep, &n, &items);
    for (size_t i = 0; i < n; i++) {
        if (mp_obj_is_type(items[i], &item_type)) {
            ((item_t *)MP_OBJ_TO_PTR(items[i]))->item = NULL;
        } else if (mp_obj_is_type(items[i], &client_type)) {
            ((client_t *)MP_OBJ_TO_PTR(items[i]))->g = NULL;
        }
    }
    bts_leave(a->b);
    a->b = NULL;
    a->keep = mp_obj_new_list(0, NULL);
    unkeep(MP_STATE_VM(btshare_adapters), self_in);
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_1(adapter_leave_obj, adapter_leave);

static item_t *new_item(adapter_t *a) {
    item_t *it = mp_obj_malloc(item_t, &item_type);

    it->adapter = a;
    it->item = NULL;
    it->fn[0] = it->fn[1] = it->fn[2] = mp_const_none;
    return it;
}

/* Add what SPEC describes; the item is kept by its adapter until it is removed. */
static mp_obj_t add(adapter_t *a, item_t *it, struct bts_spec *spec) {
    spec->user = it;
    it->item = bts_add(a->b, spec);
    if (!it->item) {
        fail();
    }
    keep(a, MP_OBJ_FROM_PTR(it));
    return MP_OBJ_FROM_PTR(it);
}

static mp_obj_t adapter_advertise(size_t n_args, const mp_obj_t *pos, mp_map_t *kw) {
    enum { A_DATA, A_SCAN_RSP, A_CONNECTABLE, A_DISCOVERABLE, A_MIN_MS, A_MAX_MS };
    static const mp_arg_t allowed[] = {
        { MP_QSTR_data, MP_ARG_REQUIRED | MP_ARG_OBJ, { .u_obj = MP_OBJ_NULL } },
        { MP_QSTR_scan_rsp, MP_ARG_OBJ, { .u_rom_obj = MP_ROM_NONE } },
        { MP_QSTR_connectable, MP_ARG_KW_ONLY | MP_ARG_BOOL, { .u_bool = false } },
        { MP_QSTR_discoverable, MP_ARG_KW_ONLY | MP_ARG_BOOL, { .u_bool = true } },
        { MP_QSTR_min_ms, MP_ARG_KW_ONLY | MP_ARG_INT, { .u_int = 0 } },
        { MP_QSTR_max_ms, MP_ARG_KW_ONLY | MP_ARG_INT, { .u_int = 0 } },
    };
    mp_arg_val_t v[MP_ARRAY_SIZE(allowed)];
    adapter_t *a = adapter_of(pos[0]);
    struct bts_spec spec = { .kind = BTS_ADVERT };
    mp_buffer_info_t data, rsp;

    mp_arg_parse_all(n_args - 1, pos + 1, kw, MP_ARRAY_SIZE(allowed), allowed, v);
    mp_get_buffer_raise(v[A_DATA].u_obj, &data, MP_BUFFER_READ);
    spec.advert.data = data.buf;
    spec.advert.data_len = (unsigned)data.len;
    if (v[A_SCAN_RSP].u_obj != mp_const_none) {
        mp_get_buffer_raise(v[A_SCAN_RSP].u_obj, &rsp, MP_BUFFER_READ);
        spec.advert.scan_rsp = rsp.buf;
        spec.advert.scan_rsp_len = (unsigned)rsp.len;
    }
    spec.advert.connectable = v[A_CONNECTABLE].u_bool;
    spec.advert.discoverable = v[A_DISCOVERABLE].u_bool;
    spec.advert.min_ms = (unsigned)v[A_MIN_MS].u_int;
    spec.advert.max_ms = (unsigned)v[A_MAX_MS].u_int;
    return add(a, new_item(a), &spec);
}
static MP_DEFINE_CONST_FUN_OBJ_KW(adapter_advertise_obj, 2, adapter_advertise);

static void on_found(struct bts_item *item, const struct bts_found *d, void *user) {
    item_t *it = user;
    mp_obj_t args[5] = { mp_obj_new_str(d->address, strlen(d->address)), mp_obj_new_bool(d->random), mp_obj_new_int(d->rssi),
                         mp_obj_new_bool(d->connectable), mp_obj_new_bytes(d->data, d->data_len) };

    (void)item;
    call(it->fn[0], 5, args);
}

static mp_obj_t adapter_scan(size_t n_args, const mp_obj_t *pos, mp_map_t *kw) {
    enum { A_FOUND, A_ACTIVE, A_AD_TYPE, A_VALUE, A_REPEAT_MS };
    static const mp_arg_t allowed[] = {
        { MP_QSTR_found, MP_ARG_REQUIRED | MP_ARG_OBJ, { .u_obj = MP_OBJ_NULL } },
        { MP_QSTR_active, MP_ARG_KW_ONLY | MP_ARG_BOOL, { .u_bool = false } },
        { MP_QSTR_ad_type, MP_ARG_KW_ONLY | MP_ARG_INT, { .u_int = 0 } },
        { MP_QSTR_value, MP_ARG_KW_ONLY | MP_ARG_OBJ, { .u_rom_obj = MP_ROM_NONE } },
        { MP_QSTR_repeat_ms, MP_ARG_KW_ONLY | MP_ARG_INT, { .u_int = 0 } },
    };
    mp_arg_val_t v[MP_ARRAY_SIZE(allowed)];
    adapter_t *a = adapter_of(pos[0]);
    struct bts_spec spec = { .kind = BTS_SCAN };
    mp_buffer_info_t value;
    item_t *it;

    mp_arg_parse_all(n_args - 1, pos + 1, kw, MP_ARRAY_SIZE(allowed), allowed, v);
    it = new_item(a);
    it->fn[0] = v[A_FOUND].u_obj;
    spec.scan.active = v[A_ACTIVE].u_bool;
    spec.scan.ad_type = (unsigned char)v[A_AD_TYPE].u_int;
    if (v[A_VALUE].u_obj != mp_const_none) {
        mp_get_buffer_raise(v[A_VALUE].u_obj, &value, MP_BUFFER_READ);
        spec.scan.value = value.buf;
        spec.scan.value_len = (unsigned)value.len;
    }
    spec.scan.repeat_ms = (unsigned)v[A_REPEAT_MS].u_int;
    spec.scan.found = on_found;
    return add(a, it, &spec);
}
static MP_DEFINE_CONST_FUN_OBJ_KW(adapter_scan_obj, 2, adapter_scan);

static void on_accepted(struct bts_item *item, int fd, const struct bts_peer *peer, void *user) {
    item_t *it = user;
    mp_obj_t args[2] = { mp_obj_new_int(fd), address_of(peer) };

    (void)item;
    call(it->fn[0], 2, args);
}

static mp_obj_t adapter_listen(size_t n_args, const mp_obj_t *pos, mp_map_t *kw) {
    enum { A_TRANSPORT, A_ACCEPTED, A_NUMBER, A_ENCRYPTED, A_SERVICE_UUID, A_SERVICE_NAME };
    static const mp_arg_t allowed[] = {
        { MP_QSTR_transport, MP_ARG_REQUIRED | MP_ARG_INT, { .u_int = 0 } },
        { MP_QSTR_accepted, MP_ARG_REQUIRED | MP_ARG_OBJ, { .u_obj = MP_OBJ_NULL } },
        { MP_QSTR_number, MP_ARG_KW_ONLY | MP_ARG_INT, { .u_int = 0 } },
        { MP_QSTR_encrypted, MP_ARG_KW_ONLY | MP_ARG_BOOL, { .u_bool = false } },
        { MP_QSTR_service_uuid, MP_ARG_KW_ONLY | MP_ARG_OBJ, { .u_rom_obj = MP_ROM_NONE } },
        { MP_QSTR_service_name, MP_ARG_KW_ONLY | MP_ARG_OBJ, { .u_rom_obj = MP_ROM_NONE } },
    };
    mp_arg_val_t v[MP_ARRAY_SIZE(allowed)];
    adapter_t *a = adapter_of(pos[0]);
    struct bts_spec spec = { .kind = BTS_LISTEN };
    mp_buffer_info_t uuid;
    item_t *it;

    mp_arg_parse_all(n_args - 1, pos + 1, kw, MP_ARRAY_SIZE(allowed), allowed, v);
    it = new_item(a);
    it->fn[0] = v[A_ACCEPTED].u_obj;
    spec.listen.transport = (enum bts_transport)v[A_TRANSPORT].u_int;
    spec.listen.number = (unsigned)v[A_NUMBER].u_int;
    spec.listen.security = v[A_ENCRYPTED].u_bool ? BTS_SEC_ENCRYPTED : BTS_SEC_NONE;
    spec.listen.accepted = on_accepted;
    if (v[A_SERVICE_UUID].u_obj != mp_const_none) {
        mp_get_buffer_raise(v[A_SERVICE_UUID].u_obj, &uuid, MP_BUFFER_READ);
        spec.listen.service_uuid = uuid.buf;
        spec.listen.service_uuid_len = (unsigned)uuid.len;
    }
    if (v[A_SERVICE_NAME].u_obj != mp_const_none) {
        spec.listen.service_name = mp_obj_str_get_str(v[A_SERVICE_NAME].u_obj);
    }
    return add(a, it, &spec);
}
static MP_DEFINE_CONST_FUN_OBJ_KW(adapter_listen_obj, 3, adapter_listen);

static void on_paired(struct bts_item *item, const struct bts_peer *peer, int ok, void *user) {
    item_t *it = user;
    mp_obj_t args[2] = { address_of(peer), mp_obj_new_bool(ok) };

    (void)item;
    call(it->fn[0], 2, args);
}

static mp_obj_t adapter_pairing(size_t n_args, const mp_obj_t *pos, mp_map_t *kw) {
    enum { A_SECONDS, A_PAIRED, A_DISCOVERABLE };
    static const mp_arg_t allowed[] = {
        { MP_QSTR_seconds, MP_ARG_INT, { .u_int = 0 } },
        { MP_QSTR_paired, MP_ARG_KW_ONLY | MP_ARG_OBJ, { .u_rom_obj = MP_ROM_NONE } },
        { MP_QSTR_discoverable, MP_ARG_KW_ONLY | MP_ARG_BOOL, { .u_bool = false } },
    };
    mp_arg_val_t v[MP_ARRAY_SIZE(allowed)];
    adapter_t *a = adapter_of(pos[0]);
    struct bts_spec spec = { .kind = BTS_PAIRING };
    item_t *it;

    mp_arg_parse_all(n_args - 1, pos + 1, kw, MP_ARRAY_SIZE(allowed), allowed, v);
    it = new_item(a);
    it->fn[0] = v[A_PAIRED].u_obj;
    spec.pairing.seconds = (unsigned)v[A_SECONDS].u_int;
    spec.pairing.paired = on_paired;
    spec.pairing.discoverable = v[A_DISCOVERABLE].u_bool;
    return add(a, it, &spec);
}
static MP_DEFINE_CONST_FUN_OBJ_KW(adapter_pairing_obj, 1, adapter_pairing);

/* ---- a GATT service ---- */

static int on_read(struct bts_item *item, unsigned chrc, const struct bts_peer *peer, unsigned char *out, void *user) {
    item_t *it = user;
    mp_obj_t args[2] = { mp_obj_new_int(chrc), address_of(peer) }, r;
    mp_buffer_info_t buf;

    (void)item;
    r = call(it->fn[0], 2, args);
    if (r == mp_const_none || !mp_get_buffer(r, &buf, MP_BUFFER_READ) || buf.len > 512) {
        return -1;
    }
    memcpy(out, buf.buf, buf.len);
    return (int)buf.len;
}

static int on_write(struct bts_item *item, unsigned chrc, const struct bts_peer *peer, const unsigned char *data, unsigned len,
    void *user) {
    item_t *it = user;
    mp_obj_t args[3] = { mp_obj_new_int(chrc), address_of(peer), mp_obj_new_bytes(data, len) };

    (void)item;
    if (it->fn[1] == mp_const_none) {
        return -1;
    }
    return call(it->fn[1], 3, args) == mp_const_false ? -1 : 0;     /* False refuses it */
}

static void on_subscribed(struct bts_item *item, unsigned chrc, const struct bts_peer *peer, int on, void *user) {
    item_t *it = user;
    mp_obj_t args[3] = { mp_obj_new_int(chrc), address_of(peer), mp_obj_new_bool(on) };

    (void)item;
    call(it->fn[2], 3, args);
}

/* gatt(uuid, characteristics, read=None, write=None, subscribed=None): each characteristic is (uuid, properties[, encrypted]). */
static mp_obj_t adapter_gatt(size_t n_args, const mp_obj_t *pos, mp_map_t *kw) {
    enum { A_UUID, A_CHRCS, A_READ, A_WRITE, A_SUBSCRIBED };
    static const mp_arg_t allowed[] = {
        { MP_QSTR_uuid, MP_ARG_REQUIRED | MP_ARG_OBJ, { .u_obj = MP_OBJ_NULL } },
        { MP_QSTR_characteristics, MP_ARG_REQUIRED | MP_ARG_OBJ, { .u_obj = MP_OBJ_NULL } },
        { MP_QSTR_read, MP_ARG_KW_ONLY | MP_ARG_OBJ, { .u_rom_obj = MP_ROM_NONE } },
        { MP_QSTR_write, MP_ARG_KW_ONLY | MP_ARG_OBJ, { .u_rom_obj = MP_ROM_NONE } },
        { MP_QSTR_subscribed, MP_ARG_KW_ONLY | MP_ARG_OBJ, { .u_rom_obj = MP_ROM_NONE } },
    };
    mp_arg_val_t v[MP_ARRAY_SIZE(allowed)];
    adapter_t *a = adapter_of(pos[0]);
    struct bts_spec spec = { .kind = BTS_GATT_SERVICE };
    struct bts_chrc chrcs[8];
    mp_buffer_info_t uuid, cu;
    size_t n, m;
    mp_obj_t *list, *one;
    item_t *it;

    mp_arg_parse_all(n_args - 1, pos + 1, kw, MP_ARRAY_SIZE(allowed), allowed, v);
    mp_get_buffer_raise(v[A_UUID].u_obj, &uuid, MP_BUFFER_READ);
    mp_obj_get_array(v[A_CHRCS].u_obj, &n, &list);
    if (n > 8) {
        mp_raise_ValueError(MP_ERROR_TEXT("a service has at most 8 characteristics"));
    }
    memset(chrcs, 0, sizeof(chrcs));
    for (size_t i = 0; i < n; i++) {
        mp_obj_get_array(list[i], &m, &one);
        if (m < 2) {
            mp_raise_ValueError(MP_ERROR_TEXT("a characteristic: (uuid, properties) or (uuid, properties, encrypted)"));
        }
        mp_get_buffer_raise(one[0], &cu, MP_BUFFER_READ);
        chrcs[i].uuid = cu.buf;
        chrcs[i].uuid_len = (unsigned)cu.len;
        chrcs[i].properties = (unsigned)mp_obj_get_int(one[1]);
        chrcs[i].encrypted = m > 2 && mp_obj_is_true(one[2]);
    }
    it = new_item(a);
    it->fn[0] = v[A_READ].u_obj;
    it->fn[1] = v[A_WRITE].u_obj;
    it->fn[2] = v[A_SUBSCRIBED].u_obj;
    spec.gatt.uuid = uuid.buf;
    spec.gatt.uuid_len = (unsigned)uuid.len;
    spec.gatt.chrcs = chrcs;
    spec.gatt.n_chrcs = (unsigned)n;
    spec.gatt.read = on_read;
    spec.gatt.write = on_write;
    spec.gatt.subscribed = on_subscribed;
    return add(a, it, &spec);
}
static MP_DEFINE_CONST_FUN_OBJ_KW(adapter_gatt_obj, 3, adapter_gatt);

/* ---- connecting ---- */

typedef struct {
    mp_obj_base_t base;
    adapter_t *adapter;
    mp_obj_t fn;
} pending_t;
static const mp_obj_type_t pending_type;

static void on_connected(struct bts *b, int fd, void *user) {
    pending_t *p = user;
    mp_obj_t args[2] = { fd >= 0 ? mp_obj_new_int(fd) : mp_const_none,
                         fd >= 0 ? mp_const_none : mp_obj_new_str(bts_why(), strlen(bts_why())) };

    (void)b;
    unkeep(p->adapter->keep, MP_OBJ_FROM_PTR(p));
    call(p->fn, 2, args);
}

/* connect(address, transport, number, done, encrypted=False, pair=False, random=False): done(fd, why). */
static mp_obj_t adapter_connect(size_t n_args, const mp_obj_t *pos, mp_map_t *kw) {
    enum { A_ADDRESS, A_TRANSPORT, A_NUMBER, A_DONE, A_ENCRYPTED, A_PAIR, A_RANDOM };
    static const mp_arg_t allowed[] = {
        { MP_QSTR_address, MP_ARG_REQUIRED | MP_ARG_OBJ, { .u_obj = MP_OBJ_NULL } },
        { MP_QSTR_transport, MP_ARG_REQUIRED | MP_ARG_INT, { .u_int = 0 } },
        { MP_QSTR_number, MP_ARG_REQUIRED | MP_ARG_INT, { .u_int = 0 } },
        { MP_QSTR_done, MP_ARG_REQUIRED | MP_ARG_OBJ, { .u_obj = MP_OBJ_NULL } },
        { MP_QSTR_encrypted, MP_ARG_KW_ONLY | MP_ARG_BOOL, { .u_bool = false } },
        { MP_QSTR_pair, MP_ARG_KW_ONLY | MP_ARG_BOOL, { .u_bool = false } },
        { MP_QSTR_random, MP_ARG_KW_ONLY | MP_ARG_BOOL, { .u_bool = false } },
    };
    mp_arg_val_t v[MP_ARRAY_SIZE(allowed)];
    adapter_t *a = adapter_of(pos[0]);
    struct bts_target t = { .done = on_connected };
    pending_t *p;

    mp_arg_parse_all(n_args - 1, pos + 1, kw, MP_ARRAY_SIZE(allowed), allowed, v);
    p = mp_obj_malloc(pending_t, &pending_type);
    p->adapter = a;
    p->fn = v[A_DONE].u_obj;
    t.address = mp_obj_str_get_str(v[A_ADDRESS].u_obj);
    t.transport = (enum bts_transport)v[A_TRANSPORT].u_int;
    t.number = (unsigned)v[A_NUMBER].u_int;
    t.security = v[A_ENCRYPTED].u_bool ? BTS_SEC_ENCRYPTED : BTS_SEC_NONE;
    t.pair = v[A_PAIR].u_bool;
    t.random = v[A_RANDOM].u_bool;
    t.user = p;
    keep(a, MP_OBJ_FROM_PTR(p));
    if (bts_connect(a->b, &t) < 0) {
        unkeep(a->keep, MP_OBJ_FROM_PTR(p));
        fail();
    }
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_KW(adapter_connect_obj, 5, adapter_connect);

static mp_obj_t adapter_disconnect(mp_obj_t self_in, mp_obj_t fd_in) {
    bts_disconnect(adapter_of(self_in)->b, mp_obj_get_int(fd_in));
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_2(adapter_disconnect_obj, adapter_disconnect);

static mp_obj_t adapter_forget(mp_obj_t self_in, mp_obj_t address) {
    if (bts_forget(adapter_of(self_in)->b, mp_obj_str_get_str(address)) < 0) {
        fail();
    }
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_2(adapter_forget_obj, adapter_forget);

static mp_obj_t key_tuple(const struct bts_key *k) {
    mp_obj_t t[4] = { mp_obj_new_bool(k->present), mp_obj_new_bool(k->authenticated), mp_obj_new_bool(k->secure_connections),
                      mp_obj_new_int(k->size) };

    return mp_obj_new_tuple(4, t);
}

/* keys(address): (classic, le), each (present, authenticated, secure_connections, size). */
static mp_obj_t adapter_keys(mp_obj_t self_in, mp_obj_t address) {
    struct bts_device_keys k;
    mp_obj_t t[2];

    if (bts_device_keys(adapter_of(self_in)->b, mp_obj_str_get_str(address), &k) < 0) {
        fail();
    }
    t[0] = key_tuple(&k.classic);
    t[1] = key_tuple(&k.le);
    return mp_obj_new_tuple(2, t);
}
static MP_DEFINE_CONST_FUN_OBJ_2(adapter_keys_obj, adapter_keys);

/* ---- a GATT client ---- */

static void gc_connected(struct bts *b, struct bts_gattc *g, void *user) {
    client_t *c = user;
    mp_obj_t args[2];

    (void)b;
    c->g = g;
    args[0] = g ? MP_OBJ_FROM_PTR(c) : mp_const_none;
    args[1] = g ? mp_const_none : mp_obj_new_str(bts_why(), strlen(bts_why()));
    if (!g) {
        unkeep(c->adapter->keep, MP_OBJ_FROM_PTR(c));   /* the library has let go of it */
    }
    call(c->connected, 2, args);
}

static void gc_disconnected(struct bts_gattc *g, void *user) {
    client_t *c = user;

    (void)g;
    c->g = NULL;    /* freed by the library after this */
    unkeep(c->adapter->keep, MP_OBJ_FROM_PTR(c));
    call(c->disconnected, 0, NULL);
}

static void gc_notified(struct bts_gattc *g, unsigned handle, const unsigned char *data, unsigned len, void *user) {
    client_t *c = user;
    mp_obj_t args[2] = { mp_obj_new_int(handle), mp_obj_new_bytes(data, len) };

    (void)g;
    call(c->notified, 2, args);
}

/* gatt_connect(address, connected, notified=None, disconnected=None, encrypted=False, pair=False, random=False) */
static mp_obj_t adapter_gatt_connect(size_t n_args, const mp_obj_t *pos, mp_map_t *kw) {
    enum { A_ADDRESS, A_CONNECTED, A_NOTIFIED, A_DISCONNECTED, A_ENCRYPTED, A_PAIR, A_RANDOM };
    static const mp_arg_t allowed[] = {
        { MP_QSTR_address, MP_ARG_REQUIRED | MP_ARG_OBJ, { .u_obj = MP_OBJ_NULL } },
        { MP_QSTR_connected, MP_ARG_REQUIRED | MP_ARG_OBJ, { .u_obj = MP_OBJ_NULL } },
        { MP_QSTR_notified, MP_ARG_KW_ONLY | MP_ARG_OBJ, { .u_rom_obj = MP_ROM_NONE } },
        { MP_QSTR_disconnected, MP_ARG_KW_ONLY | MP_ARG_OBJ, { .u_rom_obj = MP_ROM_NONE } },
        { MP_QSTR_encrypted, MP_ARG_KW_ONLY | MP_ARG_BOOL, { .u_bool = false } },
        { MP_QSTR_pair, MP_ARG_KW_ONLY | MP_ARG_BOOL, { .u_bool = false } },
        { MP_QSTR_random, MP_ARG_KW_ONLY | MP_ARG_BOOL, { .u_bool = false } },
    };
    mp_arg_val_t v[MP_ARRAY_SIZE(allowed)];
    adapter_t *a = adapter_of(pos[0]);
    struct bts_gatt_target t = { .connected = gc_connected, .disconnected = gc_disconnected, .notified = gc_notified };
    client_t *c;

    mp_arg_parse_all(n_args - 1, pos + 1, kw, MP_ARRAY_SIZE(allowed), allowed, v);
    c = mp_obj_malloc(client_t, &client_type);
    c->adapter = a;
    c->g = NULL;
    c->connected = v[A_CONNECTED].u_obj;
    c->notified = v[A_NOTIFIED].u_obj;
    c->disconnected = v[A_DISCONNECTED].u_obj;
    t.address = mp_obj_str_get_str(v[A_ADDRESS].u_obj);
    t.security = v[A_ENCRYPTED].u_bool ? BTS_SEC_ENCRYPTED : BTS_SEC_NONE;
    t.pair = v[A_PAIR].u_bool;
    t.random = v[A_RANDOM].u_bool;
    t.user = c;
    keep(a, MP_OBJ_FROM_PTR(c));
    if (bts_gatt_connect(a->b, &t) < 0) {
        unkeep(a->keep, MP_OBJ_FROM_PTR(c));
        fail();
    }
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_KW(adapter_gatt_connect_obj, 3, adapter_gatt_connect);

static client_t *client_of(mp_obj_t self_in) {
    client_t *c = MP_OBJ_TO_PTR(self_in);

    if (!c->g) {
        mp_raise_msg(&mp_type_OSError, MP_ERROR_TEXT("the GATT connection is not there"));
    }
    return c;
}

static mp_obj_t client_mtu(mp_obj_t self_in) {
    return mp_obj_new_int(bts_gattc_mtu(client_of(self_in)->g));
}
static MP_DEFINE_CONST_FUN_OBJ_1(client_mtu_obj, client_mtu);

/* characteristics(): a list of (handle, properties, uuid, service uuid, service handle) */
static mp_obj_t client_characteristics(mp_obj_t self_in) {
    const struct bts_gattc_chrc *t;
    unsigned n = bts_gattc_table(client_of(self_in)->g, &t);
    mp_obj_t list = mp_obj_new_list(0, NULL);

    for (unsigned i = 0; i < n; i++) {
        mp_obj_t e[5] = { mp_obj_new_int(t[i].handle), mp_obj_new_int(t[i].properties), mp_obj_new_bytes(t[i].uuid, t[i].uuid_len),
                          mp_obj_new_bytes(t[i].service, t[i].service_len), mp_obj_new_int(t[i].service_handle) };

        mp_obj_list_append(list, mp_obj_new_tuple(5, e));
    }
    return list;
}
static MP_DEFINE_CONST_FUN_OBJ_1(client_characteristics_obj, client_characteristics);

/* descriptors(): a list of (handle, the handle of its characteristic, uuid) */
static mp_obj_t client_descriptors(mp_obj_t self_in) {
    const struct bts_gattc_desc *t;
    unsigned n = bts_gattc_descriptors(client_of(self_in)->g, &t);
    mp_obj_t list = mp_obj_new_list(0, NULL);

    for (unsigned i = 0; i < n; i++) {
        mp_obj_t e[3] = { mp_obj_new_int(t[i].handle), mp_obj_new_int(t[i].characteristic), mp_obj_new_bytes(t[i].uuid, t[i].uuid_len) };

        mp_obj_list_append(list, mp_obj_new_tuple(3, e));
    }
    return list;
}
static MP_DEFINE_CONST_FUN_OBJ_1(client_descriptors_obj, client_descriptors);

static call_t *new_call(client_t *c, mp_obj_t fn) {
    call_t *k = mp_obj_malloc(call_t, &call_type);

    k->client = c;
    k->fn = fn;
    keep(c->adapter, MP_OBJ_FROM_PTR(k));
    return k;
}

static void gc_read_done(struct bts_gattc *g, int status, const unsigned char *data, unsigned len, void *user) {
    call_t *k = user;
    mp_obj_t args[2] = { mp_obj_new_int(status), status ? mp_const_none : mp_obj_new_bytes(data, len) };

    (void)g;
    unkeep(k->client->adapter->keep, MP_OBJ_FROM_PTR(k));
    call(k->fn, 2, args);
}

static void gc_done(struct bts_gattc *g, int status, void *user) {
    call_t *k = user;
    mp_obj_t args[1] = { mp_obj_new_int(status) };

    (void)g;
    unkeep(k->client->adapter->keep, MP_OBJ_FROM_PTR(k));
    call(k->fn, 1, args);
}

/* read(handle, done): done(status, data) */
static mp_obj_t client_read(mp_obj_t self_in, mp_obj_t handle, mp_obj_t fn) {
    client_t *c = client_of(self_in);
    call_t *k = new_call(c, fn);

    if (bts_gattc_read(c->g, (unsigned)mp_obj_get_int(handle), gc_read_done, k) < 0) {
        unkeep(c->adapter->keep, MP_OBJ_FROM_PTR(k));
        fail();
    }
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_3(client_read_obj, client_read);

/* write(handle, data, done=None, answer=True): done(status) */
static mp_obj_t client_write(size_t n_args, const mp_obj_t *pos, mp_map_t *kw) {
    enum { A_HANDLE, A_DATA, A_DONE, A_ANSWER };
    static const mp_arg_t allowed[] = {
        { MP_QSTR_handle, MP_ARG_REQUIRED | MP_ARG_INT, { .u_int = 0 } },
        { MP_QSTR_data, MP_ARG_REQUIRED | MP_ARG_OBJ, { .u_obj = MP_OBJ_NULL } },
        { MP_QSTR_done, MP_ARG_OBJ, { .u_rom_obj = MP_ROM_NONE } },
        { MP_QSTR_answer, MP_ARG_KW_ONLY | MP_ARG_BOOL, { .u_bool = true } },
    };
    mp_arg_val_t v[MP_ARRAY_SIZE(allowed)];
    client_t *c = client_of(pos[0]);
    mp_buffer_info_t data;
    call_t *k;

    mp_arg_parse_all(n_args - 1, pos + 1, kw, MP_ARRAY_SIZE(allowed), allowed, v);
    mp_get_buffer_raise(v[A_DATA].u_obj, &data, MP_BUFFER_READ);
    k = new_call(c, v[A_DONE].u_obj);
    if (bts_gattc_write(c->g, (unsigned)v[A_HANDLE].u_int, data.buf, (unsigned)data.len, v[A_ANSWER].u_bool, gc_done, k) < 0) {
        unkeep(c->adapter->keep, MP_OBJ_FROM_PTR(k));
        fail();
    }
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_KW(client_write_obj, 3, client_write);

/* subscribe(handle, on=True, done=None): done(status) */
static mp_obj_t client_subscribe(size_t n_args, const mp_obj_t *args) {
    client_t *c = client_of(args[0]);
    call_t *k = new_call(c, n_args > 3 ? args[3] : mp_const_none);

    if (bts_gattc_subscribe(c->g, (unsigned)mp_obj_get_int(args[1]), n_args > 2 ? mp_obj_is_true(args[2]) : 1, gc_done, k) < 0) {
        unkeep(c->adapter->keep, MP_OBJ_FROM_PTR(k));
        fail();
    }
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(client_subscribe_obj, 2, 4, client_subscribe);

static mp_obj_t client_close(mp_obj_t self_in) {
    client_t *c = MP_OBJ_TO_PTR(self_in);

    if (c->g) {
        bts_gattc_close(c->g);  /* the library frees it at the next dispatch, without calling "disconnected" */
        c->g = NULL;
            unkeep(c->adapter->keep, self_in);
    }
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_1(client_close_obj, client_close);

/* ---- an item ---- */

static item_t *item_of(mp_obj_t self_in) {
    item_t *it = MP_OBJ_TO_PTR(self_in);

    if (!it->item) {
        mp_raise_msg(&mp_type_OSError, MP_ERROR_TEXT("the item was removed"));
    }
    return it;
}

static mp_obj_t item_remove(mp_obj_t self_in) {
    item_t *it = MP_OBJ_TO_PTR(self_in);

    if (it->item) {
        bts_remove(it->item);
        it->item = NULL;
        unkeep(it->adapter->keep, self_in);
    }
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_1(item_remove_obj, item_remove);

static mp_obj_t item_state(mp_obj_t self_in) {
    return mp_obj_new_int(bts_state(item_of(self_in)->item));
}
static MP_DEFINE_CONST_FUN_OBJ_1(item_state_obj, item_state);

static mp_obj_t item_number(mp_obj_t self_in) {
    return mp_obj_new_int(bts_number(item_of(self_in)->item));
}
static MP_DEFINE_CONST_FUN_OBJ_1(item_number_obj, item_number);

/* notify(characteristic, data[, address]): to every device that subscribed, or to one */
static mp_obj_t item_notify(size_t n_args, const mp_obj_t *args) {
    item_t *it = item_of(args[0]);
    mp_buffer_info_t data;
    int r;

    mp_get_buffer_raise(args[2], &data, MP_BUFFER_READ);
    if (n_args > 3 && args[3] != mp_const_none) {
        struct bts_peer peer = { .address = mp_obj_str_get_str(args[3]) };

        r = bts_notify_to(it->item, (unsigned)mp_obj_get_int(args[1]), &peer, data.buf, (unsigned)data.len);
    } else {
        r = bts_notify(it->item, (unsigned)mp_obj_get_int(args[1]), data.buf, (unsigned)data.len);
    }
    if (r < 0) {
        fail();
    }
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(item_notify_obj, 3, 4, item_notify);

/* ---- the types ---- */

static const mp_rom_map_elem_t adapter_locals_table[] = {
    { MP_ROM_QSTR(MP_QSTR_fd), MP_ROM_PTR(&adapter_fd_obj) },
    { MP_ROM_QSTR(MP_QSTR_dispatch), MP_ROM_PTR(&adapter_dispatch_obj) },
    { MP_ROM_QSTR(MP_QSTR_address), MP_ROM_PTR(&adapter_address_obj) },
    { MP_ROM_QSTR(MP_QSTR_leave), MP_ROM_PTR(&adapter_leave_obj) },
    { MP_ROM_QSTR(MP_QSTR_advertise), MP_ROM_PTR(&adapter_advertise_obj) },
    { MP_ROM_QSTR(MP_QSTR_scan), MP_ROM_PTR(&adapter_scan_obj) },
    { MP_ROM_QSTR(MP_QSTR_listen), MP_ROM_PTR(&adapter_listen_obj) },
    { MP_ROM_QSTR(MP_QSTR_pairing), MP_ROM_PTR(&adapter_pairing_obj) },
    { MP_ROM_QSTR(MP_QSTR_gatt), MP_ROM_PTR(&adapter_gatt_obj) },
    { MP_ROM_QSTR(MP_QSTR_connect), MP_ROM_PTR(&adapter_connect_obj) },
    { MP_ROM_QSTR(MP_QSTR_disconnect), MP_ROM_PTR(&adapter_disconnect_obj) },
    { MP_ROM_QSTR(MP_QSTR_gatt_connect), MP_ROM_PTR(&adapter_gatt_connect_obj) },
    { MP_ROM_QSTR(MP_QSTR_forget), MP_ROM_PTR(&adapter_forget_obj) },
    { MP_ROM_QSTR(MP_QSTR_keys), MP_ROM_PTR(&adapter_keys_obj) },
};
static MP_DEFINE_CONST_DICT(adapter_locals, adapter_locals_table);
static MP_DEFINE_CONST_OBJ_TYPE(adapter_type, MP_QSTR_Adapter, MP_TYPE_FLAG_NONE, locals_dict, &adapter_locals);

static const mp_rom_map_elem_t item_locals_table[] = {
    { MP_ROM_QSTR(MP_QSTR_remove), MP_ROM_PTR(&item_remove_obj) },
    { MP_ROM_QSTR(MP_QSTR_state), MP_ROM_PTR(&item_state_obj) },
    { MP_ROM_QSTR(MP_QSTR_number), MP_ROM_PTR(&item_number_obj) },
    { MP_ROM_QSTR(MP_QSTR_notify), MP_ROM_PTR(&item_notify_obj) },
};
static MP_DEFINE_CONST_DICT(item_locals, item_locals_table);
static MP_DEFINE_CONST_OBJ_TYPE(item_type, MP_QSTR_Item, MP_TYPE_FLAG_NONE, locals_dict, &item_locals);

static const mp_rom_map_elem_t client_locals_table[] = {
    { MP_ROM_QSTR(MP_QSTR_mtu), MP_ROM_PTR(&client_mtu_obj) },
    { MP_ROM_QSTR(MP_QSTR_characteristics), MP_ROM_PTR(&client_characteristics_obj) },
    { MP_ROM_QSTR(MP_QSTR_descriptors), MP_ROM_PTR(&client_descriptors_obj) },
    { MP_ROM_QSTR(MP_QSTR_read), MP_ROM_PTR(&client_read_obj) },
    { MP_ROM_QSTR(MP_QSTR_write), MP_ROM_PTR(&client_write_obj) },
    { MP_ROM_QSTR(MP_QSTR_subscribe), MP_ROM_PTR(&client_subscribe_obj) },
    { MP_ROM_QSTR(MP_QSTR_close), MP_ROM_PTR(&client_close_obj) },
};
static MP_DEFINE_CONST_DICT(client_locals, client_locals_table);
static MP_DEFINE_CONST_OBJ_TYPE(client_type, MP_QSTR_GattClient, MP_TYPE_FLAG_NONE, locals_dict, &client_locals);

static MP_DEFINE_CONST_OBJ_TYPE(call_type, MP_QSTR_Call, MP_TYPE_FLAG_NONE);
static MP_DEFINE_CONST_OBJ_TYPE(pending_type, MP_QSTR_Pending, MP_TYPE_FLAG_NONE);

static const mp_rom_map_elem_t module_globals_table[] = {
    { MP_ROM_QSTR(MP_QSTR___name__), MP_ROM_QSTR(MP_QSTR_btshare) },
    { MP_ROM_QSTR(MP_QSTR_join), MP_ROM_PTR(&mod_join_obj) },
    { MP_ROM_QSTR(MP_QSTR_read), MP_ROM_PTR(&mod_read_obj) },
    { MP_ROM_QSTR(MP_QSTR_write), MP_ROM_PTR(&mod_write_obj) },
    { MP_ROM_QSTR(MP_QSTR_ABI), MP_ROM_INT(BTS_ABI) },
    { MP_ROM_QSTR(MP_QSTR_L2CAP), MP_ROM_INT(BTS_L2CAP) },
    { MP_ROM_QSTR(MP_QSTR_RFCOMM), MP_ROM_INT(BTS_RFCOMM) },
    { MP_ROM_QSTR(MP_QSTR_READ), MP_ROM_INT(BTS_CHRC_READ) },
    { MP_ROM_QSTR(MP_QSTR_WRITE), MP_ROM_INT(BTS_CHRC_WRITE) },
    { MP_ROM_QSTR(MP_QSTR_WRITE_NO_ANSWER), MP_ROM_INT(BTS_CHRC_WRITE_NO_ANSWER) },
    { MP_ROM_QSTR(MP_QSTR_NOTIFY), MP_ROM_INT(BTS_CHRC_NOTIFY) },
    { MP_ROM_QSTR(MP_QSTR_PENDING), MP_ROM_INT(BTS_ITEM_PENDING) },
    { MP_ROM_QSTR(MP_QSTR_UP), MP_ROM_INT(BTS_ITEM_UP) },
    { MP_ROM_QSTR(MP_QSTR_DOWN), MP_ROM_INT(BTS_ITEM_DOWN) },
};
static MP_DEFINE_CONST_DICT(module_globals, module_globals_table);

const mp_obj_module_t btshare_user_cmodule = {
    .base = { &mp_type_module },
    .globals = (mp_obj_dict_t *)&module_globals,
};
MP_REGISTER_MODULE(MP_QSTR_btshare, btshare_user_cmodule);
