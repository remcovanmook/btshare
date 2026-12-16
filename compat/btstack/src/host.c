// SPDX-License-Identifier: BSD-2-Clause
/*
 * BTstack's API on btshare: the functions that a program for BTstack calls, done with an adapter
 * that is shared. It is compiled against BTstack's own headers, so a program needs no changes.
 *
 * What is here is the LE peripheral: advertising, the ATT server with its database, pairing, and
 * scanning. BTstack's run loop, its utilities and the code that reads its attribute database
 * are BTstack's own sources, built in as they are. See the README for what is not here, and for
 * where a shared adapter behaves otherwise than an adapter of BTstack's own.
 */
#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "btshare.h"

#include "btstack.h"
#include "btstack_run_loop_posix.h"

#define MAX_SVCS	8
#define MAX_CHRS	8	/* in a service: btshare's limit */
#define MAX_CONNS	8
#define FIRST_CON	0x40

struct chr {
	uint16_t value_handle, ccc_handle;
	uint16_t flags;		/* of the value, from the database */
	uint8_t props;
	const uint8_t *value;	/* what the database holds, for a value that is not the program's to give */
	uint16_t value_len;
};

struct svc {
	struct bts_item *item;
	unsigned n;
	struct chr chr[MAX_CHRS];
	unsigned char w_uuid[16], w_chr[MAX_CHRS][16];
	unsigned uuid_len;
	struct bts_chrc chrcs[MAX_CHRS];
};

struct conn {
	int used;
	hci_con_handle_t handle;
	bd_addr_t addr;
	int random;
};

static struct bts *bts;
static const uint8_t *database;
static att_read_callback_t read_cb;
static att_write_callback_t write_cb;
static btstack_packet_handler_t att_handler;
static btstack_linked_list_t hci_handlers, sm_handlers, service_handlers, send_now;
static struct svc svcs[MAX_SVCS];
static unsigned n_svcs;
static struct conn conns[MAX_CONNS];
static hci_con_handle_t next_con = FIRST_CON;
static btstack_data_source_t source;
static btstack_timer_source_t tick, soon;
static int soon_set, want_send_now, want_working, wants_pairing;
static struct bts_item *pairing;

static struct {
	uint8_t data[31], rsp[31];
	unsigned data_len, rsp_len;
	int discoverable, connectable, enabled;
	uint16_t min, max;
	struct bts_item *item;
} adv = { .connectable = 1, .min = 0x0800, .max = 0x0800 };

static struct {
	int active;
	struct bts_item *item;
} scan;

/* ---- events: BTstack gives them as packets ---- */

static void emit(btstack_linked_list_t *handlers, uint8_t *packet, uint16_t size)
{
	btstack_linked_list_iterator_t it;

	btstack_linked_list_iterator_init(&it, handlers);
	while (btstack_linked_list_iterator_has_next(&it)) {
		btstack_packet_callback_registration_t *r = (btstack_packet_callback_registration_t *)btstack_linked_list_iterator_next(&it);

		r->callback(HCI_EVENT_PACKET, 0, packet, size);
	}
}

static void emit_att(uint8_t *packet, uint16_t size)
{
	btstack_linked_list_iterator_t it;

	if (att_handler)
		att_handler(HCI_EVENT_PACKET, 0, packet, size);
	btstack_linked_list_iterator_init(&it, &service_handlers);
	while (btstack_linked_list_iterator_has_next(&it)) {
		att_service_handler_t *h = (att_service_handler_t *)btstack_linked_list_iterator_next(&it);

		if (h->packet_handler)
			h->packet_handler(HCI_EVENT_PACKET, 0, packet, size);
	}
}

/* What a program asked to be called back for, from the run loop and not from within its own call. */
static void soon_handler(btstack_timer_source_t *ts)
{
	(void)ts;
	soon_set = 0;
	if (want_working) {
		uint8_t ev[] = { BTSTACK_EVENT_STATE, 1, HCI_STATE_WORKING };

		want_working = 0;
		emit(&hci_handlers, ev, sizeof(ev));
	}
	if (want_send_now) {
		uint8_t ev[] = { ATT_EVENT_CAN_SEND_NOW, 0 };

		want_send_now = 0;
		emit_att(ev, sizeof(ev));
	}
	while (!btstack_linked_list_empty(&send_now)) {
		btstack_context_callback_registration_t *r = (btstack_context_callback_registration_t *)btstack_linked_list_pop(&send_now);

		r->callback(r->context);
	}
}

static void soon_arm(void)
{
	if (soon_set)
		return;
	soon_set = 1;
	btstack_run_loop_set_timer_handler(&soon, soon_handler);
	btstack_run_loop_set_timer(&soon, 0);
	btstack_run_loop_add_timer(&soon);
}

void hci_add_event_handler(btstack_packet_callback_registration_t *r)
{
	btstack_linked_list_add_tail(&hci_handlers, (btstack_linked_item_t *)r);
}

void hci_remove_event_handler(btstack_packet_callback_registration_t *r)
{
	btstack_linked_list_remove(&hci_handlers, (btstack_linked_item_t *)r);
}

void sm_add_event_handler(btstack_packet_callback_registration_t *r)
{
	btstack_linked_list_add_tail(&sm_handlers, (btstack_linked_item_t *)r);
}

void sm_remove_event_handler(btstack_packet_callback_registration_t *r)
{
	btstack_linked_list_remove(&sm_handlers, (btstack_linked_item_t *)r);
}

/* ---- connections: btshare knows devices by address, BTstack by a number ---- */

static void addr_from(bd_addr_t out, const char *address)
{
	unsigned b[6] = { 0 };
	int i;

	sscanf(address, "%x:%x:%x:%x:%x:%x", &b[0], &b[1], &b[2], &b[3], &b[4], &b[5]);
	for (i = 0; i < 6; i++)
		out[i] = (uint8_t)b[i];
}

static struct conn *conn_of(const struct bts_peer *peer, int make)
{
	bd_addr_t a;
	int i;

	addr_from(a, peer->address);
	for (i = 0; i < MAX_CONNS; i++)
		if (conns[i].used && !memcmp(conns[i].addr, a, 6))
			return &conns[i];
	if (!make)
		return NULL;
	for (i = 0; i < MAX_CONNS; i++)
		if (!conns[i].used) {
			conns[i].used = 1;
			conns[i].handle = next_con++;
			conns[i].random = peer->random;
			memcpy(conns[i].addr, a, 6);
			return &conns[i];
		}
	return NULL;
}

static void on_link(struct bts *b, const struct bts_peer *peer, int up, void *user)
{
	struct conn *c;

	(void)b;
	(void)user;
	if (up) {
		uint8_t gap[34] = { HCI_EVENT_META_GAP, 32, GAP_SUBEVENT_LE_CONNECTION_COMPLETE };
		uint8_t le[21] = { HCI_EVENT_LE_META, 19, HCI_SUBEVENT_LE_CONNECTION_COMPLETE };
		uint8_t att[11] = { ATT_EVENT_CONNECTED, 9 };

		if (!adv.item || conn_of(peer, 0))
			return;	/* not through this program's advertisement */
		c = conn_of(peer, 1);
		if (!c)
			return;
		little_endian_store_16(le, 4, c->handle);
		le[6] = 1;	/* the peripheral */
		le[7] = (uint8_t)(c->random ? 1 : 0);
		reverse_bd_addr(c->addr, &le[8]);
		little_endian_store_16(le, 14, 24);
		little_endian_store_16(le, 18, 72);
		memcpy(gap + 3, le + 3, 11);	/* status, handle, role, the address: at the same places */
		little_endian_store_16(gap, 26, 24);
		little_endian_store_16(gap, 30, 72);
		emit(&hci_handlers, le, sizeof(le));
		emit(&hci_handlers, gap, sizeof(gap));
		att[2] = le[7];
		reverse_bd_addr(c->addr, &att[3]);
		little_endian_store_16(att, 9, c->handle);
		emit_att(att, sizeof(att));
	} else {
		uint8_t hci[6] = { HCI_EVENT_DISCONNECTION_COMPLETE, 4, 0 };
		uint8_t att[4] = { ATT_EVENT_DISCONNECTED, 2 };

		c = conn_of(peer, 0);
		if (!c)
			return;
		c->used = 0;
		little_endian_store_16(hci, 3, c->handle);
		hci[5] = ERROR_CODE_REMOTE_USER_TERMINATED_CONNECTION;
		little_endian_store_16(att, 2, c->handle);
		emit_att(att, sizeof(att));
		emit(&hci_handlers, hci, sizeof(hci));
	}
}

/* btshare does not end a link: other programs may be using it. */
uint8_t gap_disconnect(hci_con_handle_t handle)
{
	(void)handle;
	return ERROR_CODE_COMMAND_DISALLOWED;
}

/* ---- the ATT server ---- */

void att_server_init(uint8_t const *db, att_read_callback_t read_callback, att_write_callback_t write_callback)
{
	database = db;
	read_cb = read_callback;
	write_cb = write_callback;
	att_set_db(db);		/* for the functions of BTstack that look things up in it */
}

void att_server_register_packet_handler(btstack_packet_handler_t handler)
{
	att_handler = handler;
}

void att_server_register_service_handler(att_service_handler_t *handler)
{
	btstack_linked_list_add_tail(&service_handlers, (btstack_linked_item_t *)handler);
}

static att_service_handler_t *handler_for(uint16_t handle)
{
	btstack_linked_list_iterator_t it;

	btstack_linked_list_iterator_init(&it, &service_handlers);
	while (btstack_linked_list_iterator_has_next(&it)) {
		att_service_handler_t *h = (att_service_handler_t *)btstack_linked_list_iterator_next(&it);

		if (handle >= h->start_handle && handle <= h->end_handle)
			return h;
	}
	return NULL;
}

static int svc_of(struct bts_item *item)
{
	unsigned i;

	for (i = 0; i < n_svcs; i++)
		if (svcs[i].item == item)
			return (int)i;
	return -1;
}

static int on_read(struct bts_item *item, unsigned k, const struct bts_peer *peer, unsigned char *out, void *user)
{
	int s = svc_of(item);
	struct conn *c = conn_of(peer, 1);
	att_service_handler_t *h;
	att_read_callback_t cb;
	struct chr *ch;

	(void)user;
	if (s < 0 || k >= svcs[s].n || !c)
		return -1;
	ch = &svcs[s].chr[k];
	if (!(ch->flags & ATT_PROPERTY_DYNAMIC)) {
		memcpy(out, ch->value, ch->value_len);
		return ch->value_len;
	}
	h = handler_for(ch->value_handle);
	cb = h ? h->read_callback : read_cb;
	return cb ? cb(c->handle, ch->value_handle, 0, out, 512) : -1;
}

static int write_to(uint16_t handle, struct conn *c, const unsigned char *data, unsigned len)
{
	att_service_handler_t *h = handler_for(handle);
	att_write_callback_t cb = h ? h->write_callback : write_cb;
	uint8_t copy[512];

	if (!cb || len > sizeof(copy))
		return -1;
	memcpy(copy, data, len);
	return cb(c->handle, handle, ATT_TRANSACTION_MODE_NONE, 0, copy, (uint16_t)len) == 0 ? 0 : -1;
}

static int on_write(struct bts_item *item, unsigned k, const struct bts_peer *peer, const unsigned char *data, unsigned len,
		    void *user)
{
	int s = svc_of(item);
	struct conn *c = conn_of(peer, 1);

	(void)user;
	if (s < 0 || k >= svcs[s].n || !c)
		return -1;
	return write_to(svcs[s].chr[k].value_handle, c, data, len);
}

/* A device subscribes by writing the characteristic's configuration: the program sees that write. */
static void on_subscribed(struct bts_item *item, unsigned k, const struct bts_peer *peer, int on, void *user)
{
	int s = svc_of(item);
	struct conn *c = conn_of(peer, 1);
	unsigned char value[2] = { 0, 0 };

	(void)user;
	if (s < 0 || k >= svcs[s].n || !c || !svcs[s].chr[k].ccc_handle)
		return;
	if (on)
		value[0] = svcs[s].chr[k].props & ATT_PROPERTY_NOTIFY ? 1 : 2;
	write_to(svcs[s].chr[k].ccc_handle, c, value, 2);
}

/* A UUID as btshare takes it: 2 or 16 bytes, as it is written. BTstack's database has the last byte first. */
static unsigned uuid_written(unsigned char out[16], const uint8_t *uuid, unsigned len)
{
	unsigned i;

	for (i = 0; i < len; i++)
		out[i] = uuid[len - 1 - i];
	return len;
}

/* Read the program's database, and give btshare the services in it. */
static void start_services(void)
{
	const uint8_t *p = database ? database + 1 : NULL;	/* after the version */
	struct svc *v = NULL;
	struct chr *ch = NULL;
	unsigned i, k;

	for (; p && little_endian_read_16(p, 0); p += little_endian_read_16(p, 0)) {
		uint16_t size = little_endian_read_16(p, 0), flags = little_endian_read_16(p, 2), handle = little_endian_read_16(p, 4);
		unsigned uuid_len = flags & ATT_PROPERTY_UUID128 ? 16 : 2;
		const uint8_t *uuid = p + 6, *value = uuid + uuid_len;
		unsigned value_len = (unsigned)size - 6 - uuid_len;
		uint16_t type = uuid_len == 2 ? little_endian_read_16(uuid, 0) : 0;

		if (type == GATT_PRIMARY_SERVICE_UUID || type == GATT_SECONDARY_SERVICE_UUID) {
			v = NULL;
			ch = NULL;
			/* the GAP and GATT services are served by whichever program serves GATT on the adapter */
			if (type == GATT_PRIMARY_SERVICE_UUID && n_svcs < MAX_SVCS &&
			    !(value_len == 2 && (little_endian_read_16(value, 0) == 0x1800 || little_endian_read_16(value, 0) == 0x1801))) {
				v = &svcs[n_svcs++];
				memset(v, 0, sizeof(*v));
				v->uuid_len = uuid_written(v->w_uuid, value, value_len);
			}
		} else if (!v) {
			continue;
		} else if (type == GATT_CHARACTERISTICS_UUID) {
			ch = NULL;
			if (v->n < MAX_CHRS && value_len >= 5) {
				ch = &v->chr[v->n];
				ch->props = value[0];
				ch->value_handle = little_endian_read_16(value, 1);
				v->chrcs[v->n].uuid_len = uuid_written(v->w_chr[v->n], value + 3, value_len - 3);
				v->chrcs[v->n].uuid = v->w_chr[v->n];
				v->n++;
			}
		} else if (ch && handle == ch->value_handle) {
			ch->flags = flags;
			ch->value = value;
			ch->value_len = (uint16_t)(value_len > 512 ? 512 : value_len);
		} else if (ch && type == GATT_CLIENT_CHARACTERISTICS_CONFIGURATION) {
			ch->ccc_handle = handle;
		}
	}
	for (i = 0; i < n_svcs; i++) {
		struct bts_spec spec = { .kind = BTS_GATT_SERVICE };

		v = &svcs[i];
		if (!v->n)
			continue;
		for (k = 0; k < v->n; k++) {
			ch = &v->chr[k];
			v->chrcs[k].properties = ch->props & (BTS_CHRC_READ | BTS_CHRC_WRITE_NO_ANSWER | BTS_CHRC_WRITE | BTS_CHRC_NOTIFY);
			if (ch->props & ATT_PROPERTY_INDICATE)
				v->chrcs[k].properties |= BTS_CHRC_NOTIFY;
			/* a value's flags say what reading and writing it takes: anything but "nothing" is encryption here */
			v->chrcs[k].encrypted = (ch->flags & (ATT_PROPERTY_READ_PERMISSION_BIT_0 | ATT_PROPERTY_READ_PERMISSION_BIT_1 |
							      ATT_PROPERTY_WRITE_PERMISSION_BIT_0 | ATT_PROPERTY_WRITE_PERMISSION_BIT_1)) != 0;
			if (v->chrcs[k].encrypted)
				wants_pairing = 1;
		}
		spec.gatt.uuid = v->w_uuid;
		spec.gatt.uuid_len = v->uuid_len;
		spec.gatt.chrcs = v->chrcs;
		spec.gatt.n_chrcs = v->n;
		spec.gatt.read = on_read;
		spec.gatt.write = on_write;
		spec.gatt.subscribed = on_subscribed;
		v->item = bts_add(bts, &spec);
		if (!v->item)
			fprintf(stderr, "btstack on btshare: a service was not added: %s\n", bts_why());
	}
}

static int by_handle(uint16_t value_handle, struct svc **s, unsigned *k)
{
	unsigned i, j;

	for (i = 0; i < n_svcs; i++)
		for (j = 0; j < svcs[i].n; j++)
			if (svcs[i].item && svcs[i].chr[j].value_handle == value_handle) {
				*s = &svcs[i];
				*k = j;
				return 0;
			}
	return -1;
}

/* A new value goes to every device that subscribed: btshare does not send to one device alone. */
uint8_t att_server_notify(hci_con_handle_t con_handle, uint16_t attribute_handle, const uint8_t *value, uint16_t value_len)
{
	struct svc *s;
	unsigned k;

	(void)con_handle;
	if (by_handle(attribute_handle, &s, &k) != 0)
		return ERROR_CODE_UNKNOWN_CONNECTION_IDENTIFIER;
	return bts_notify(s->item, k, value, value_len) == 0 ? ERROR_CODE_SUCCESS : ERROR_CODE_UNSPECIFIED_ERROR;
}

uint8_t att_server_indicate(hci_con_handle_t con_handle, uint16_t attribute_handle, const uint8_t *value, uint16_t value_len)
{
	return att_server_notify(con_handle, attribute_handle, value, value_len);
}

void att_server_request_can_send_now_event(hci_con_handle_t con_handle)
{
	(void)con_handle;
	want_send_now = 1;
	soon_arm();
}

uint8_t att_server_register_can_send_now_callback(btstack_context_callback_registration_t *r, hci_con_handle_t con_handle)
{
	(void)con_handle;
	btstack_linked_list_add_tail(&send_now, (btstack_linked_item_t *)r);
	soon_arm();
	return ERROR_CODE_SUCCESS;
}

uint8_t att_server_request_to_send_notification(btstack_context_callback_registration_t *r, hci_con_handle_t con_handle)
{
	return att_server_register_can_send_now_callback(r, con_handle);
}

uint8_t att_server_request_to_send_indication(btstack_context_callback_registration_t *r, hci_con_handle_t con_handle)
{
	return att_server_register_can_send_now_callback(r, con_handle);
}

uint16_t att_server_get_mtu(hci_con_handle_t con_handle)
{
	(void)con_handle;
	return 23;	/* what every link can carry: the real size is not told */
}

/* ---- advertising ---- */

/* Data that the program made: without its flags field, which btshare adds. */
static void raw_to(uint8_t *buf, unsigned *len, const uint8_t *data, unsigned n, int *discoverable)
{
	unsigned at = 0;

	*len = 0;
	while (at + 1 < n && data[at]) {
		unsigned l = data[at];

		if (at + 1 + l > n)
			return;
		if (data[at + 1] == BLUETOOTH_DATA_TYPE_FLAGS) {
			if (discoverable && l >= 2)
				*discoverable = (data[at + 2] & 0x03) != 0;
		} else if (*len + 1 + l <= 31) {
			memcpy(buf + *len, data + at, l + 1);
			*len += l + 1;
		}
		at += 1 + l;
	}
}

static void adv_apply(void)
{
	struct bts_spec spec = { .kind = BTS_ADVERT };

	if (adv.item)
		bts_remove(adv.item);
	adv.item = NULL;
	if (!bts || !adv.enabled)
		return;
	spec.advert.data = adv.data;
	spec.advert.data_len = adv.data_len;
	spec.advert.scan_rsp = adv.rsp_len ? adv.rsp : NULL;
	spec.advert.scan_rsp_len = adv.rsp_len;
	spec.advert.connectable = adv.connectable;
	spec.advert.discoverable = adv.discoverable && adv.data_len <= 28;
	spec.advert.min_ms = adv.min * 5u / 8;	/* in units of 0.625 ms */
	spec.advert.max_ms = adv.max * 5u / 8;
	adv.item = bts_add(bts, &spec);
	if (!adv.item)
		fprintf(stderr, "btstack on btshare: not advertising: %s\n", bts_why());
}

void gap_advertisements_set_params(uint16_t adv_int_min, uint16_t adv_int_max, uint8_t adv_type, uint8_t direct_address_typ,
				   bd_addr_t direct_address, uint8_t channel_map, uint8_t filter_policy)
{
	(void)direct_address_typ;
	(void)direct_address;
	(void)channel_map;
	(void)filter_policy;
	adv.min = adv_int_min;
	adv.max = adv_int_max;
	adv.connectable = adv_type == 0;	/* 0: connectable and scannable, the usual one */
	adv_apply();
}

void gap_advertisements_set_data(uint8_t advertising_data_length, uint8_t *advertising_data)
{
	raw_to(adv.data, &adv.data_len, advertising_data, advertising_data_length, &adv.discoverable);
	adv_apply();
}

void gap_scan_response_set_data(uint8_t scan_response_data_length, uint8_t *scan_response_data)
{
	raw_to(adv.rsp, &adv.rsp_len, scan_response_data, scan_response_data_length, NULL);
	adv_apply();
}

/* As in BTstack, advertising goes on by itself after a connection: the program does not start it again. */
void gap_advertisements_enable(int enabled)
{
	adv.enabled = enabled;
	adv_apply();
}

/* ---- scanning ---- */

static void found(struct bts_item *item, const struct bts_found *dev, void *user)
{
	uint8_t ev[12 + 62] = { GAP_EVENT_ADVERTISING_REPORT };
	unsigned n = dev->data_len > 62 ? 62 : dev->data_len;
	bd_addr_t a;

	(void)item;
	(void)user;
	ev[1] = (uint8_t)(10 + n);
	ev[2] = (uint8_t)(dev->connectable ? 0 : 3);
	ev[3] = (uint8_t)(dev->random ? 1 : 0);
	addr_from(a, dev->address);
	reverse_bd_addr(a, &ev[4]);
	ev[10] = (uint8_t)dev->rssi;
	ev[11] = (uint8_t)n;
	memcpy(ev + 12, dev->data, n);
	emit(&hci_handlers, ev, (uint16_t)(12 + n));
}

void gap_set_scan_parameters(uint8_t scan_type, uint16_t scan_interval, uint16_t scan_window)
{
	(void)scan_interval;
	(void)scan_window;
	scan.active = scan_type == 1;
}

uint8_t gap_set_scan_params(uint8_t scan_type, uint16_t scan_interval, uint16_t scan_window, uint8_t scanning_filter_policy)
{
	(void)scanning_filter_policy;
	gap_set_scan_parameters(scan_type, scan_interval, scan_window);
	return ERROR_CODE_SUCCESS;
}

void gap_start_scan(void)
{
	struct bts_spec spec = { .kind = BTS_SCAN };

	if (!bts || scan.item)
		return;
	spec.scan.active = scan.active;
	spec.scan.repeat_ms = 1000;
	spec.scan.found = found;
	scan.item = bts_add(bts, &spec);
}

void gap_stop_scan(void)
{
	if (scan.item)
		bts_remove(scan.item);
	scan.item = NULL;
}

/* ---- pairing: btshare keeps the keys, and pairing is "just works" ---- */

void sm_init(void)
{
}

void sm_set_io_capabilities(io_capability_t io_capability)
{
	(void)io_capability;
}

void sm_set_authentication_requirements(uint8_t auth_req)
{
	if (auth_req & SM_AUTHREQ_BONDING)
		wants_pairing = 1;
}

void sm_just_works_confirm(hci_con_handle_t con_handle)
{
	(void)con_handle;
}

static void on_paired(struct bts_item *item, const struct bts_peer *peer, int ok, void *user)
{
	uint8_t ev[14] = { SM_EVENT_PAIRING_COMPLETE, 12 };
	struct conn *c = conn_of(peer, 1);

	(void)item;
	(void)user;
	if (!c)
		return;
	little_endian_store_16(ev, 2, c->handle);
	ev[4] = (uint8_t)(c->random ? 1 : 0);
	reverse_bd_addr(c->addr, &ev[5]);
	ev[11] = ok ? ERROR_CODE_SUCCESS : ERROR_CODE_AUTHENTICATION_FAILURE;
	emit(&sm_handlers, ev, sizeof(ev));
}

void gap_delete_bonding(bd_addr_type_t address_type, bd_addr_t address)
{
	(void)address_type;
	if (bts)
		bts_forget(bts, bd_addr_to_str(address));
}

/* ---- the start ---- */

void l2cap_init(void)
{
}

void gap_local_bd_addr(bd_addr_t address_buffer)
{
	memset(address_buffer, 0, 6);
	if (bts)
		addr_from(address_buffer, bts_adapter(bts));
}

static void dispatch(void)
{
	if (bts && bts_dispatch(bts) != 0) {
		fprintf(stderr, "btstack on btshare: the adapter's management socket failed\n");
		exit(1);
	}
}

static void source_handler(btstack_data_source_t *ds, btstack_data_source_callback_type_t type)
{
	(void)ds;
	(void)type;
	dispatch();
}

static void tick_handler(btstack_timer_source_t *ts)
{
	dispatch();	/* btshare tries things again by the clock too */
	btstack_run_loop_set_timer(ts, 500);
	btstack_run_loop_add_timer(ts);
}

static const struct bts_events events = { .link = on_link };

int hci_power_control(HCI_POWER_MODE mode)
{
	struct bts_config config = { .events = &events };
	extern char *program_invocation_short_name;
	const char *from = getenv("BTSHARE_NAME");
	char name[33];
	unsigned n = 0;

	if (mode != HCI_POWER_ON) {
		if (bts) {
			btstack_run_loop_remove_data_source(&source);
			btstack_run_loop_remove_timer(&tick);
			bts_leave(bts);	/* takes its items with it */
		}
		bts = NULL;
		adv.item = scan.item = pairing = NULL;
		n_svcs = 0;
		return 0;
	}
	if (bts)
		return 0;
	if (!from || !*from)
		from = program_invocation_short_name;
	for (; *from && n < 32; from++)
		if (isalnum((unsigned char)*from) || *from == '_' || *from == '-')
			name[n++] = *from;
	name[n] = 0;
	config.name = n ? name : "btstack";
	config.adapter = getenv("BTSHARE_ADAPTER");
	bts = bts_join(&config);
	if (!bts) {
		fprintf(stderr, "btstack on btshare: %s\n", bts_why());
		return -1;
	}
	btstack_run_loop_set_data_source_fd(&source, bts_fd(bts));
	btstack_run_loop_set_data_source_handler(&source, source_handler);
	btstack_run_loop_enable_data_source_callbacks(&source, DATA_SOURCE_CALLBACK_READ);
	btstack_run_loop_add_data_source(&source);
	btstack_run_loop_set_timer_handler(&tick, tick_handler);
	btstack_run_loop_set_timer(&tick, 500);
	btstack_run_loop_add_timer(&tick);
	start_services();
	if (wants_pairing) {
		struct bts_spec spec = { .kind = BTS_PAIRING };

		spec.pairing.paired = on_paired;
		pairing = bts_add(bts, &spec);
		if (!pairing)
			fprintf(stderr, "btstack on btshare: devices cannot pair now: %s\n", bts_why());
	}
	adv_apply();
	want_working = 1;
	soon_arm();
	return 0;
}

int btstack_main(int argc, const char *argv[]);

__attribute__((weak)) int main(int argc, const char *argv[])
{
	setvbuf(stdout, NULL, _IOLBF, 0);
	btstack_run_loop_init(btstack_run_loop_posix_get_instance());
	btstack_main(argc, argv);
	btstack_run_loop_execute();
	return 0;
}
