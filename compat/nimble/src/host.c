// SPDX-License-Identifier: BSD-2-Clause
/*
 * A NimBLE host on btshare: the functions that a program for NimBLE calls, done with an adapter
 * that is shared. It is compiled against NimBLE's own headers, so a program needs no changes.
 *
 * What is here is the peripheral: advertising, a GATT server, pairing, and scanning. See the
 * README for what is not, and for where a shared adapter behaves otherwise than an ESP32's own.
 *
 * Everything runs on one thread, from nimble_port_run().
 */
#include <ctype.h>
#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "btshare.h"

#include "esp_err.h"
#include "host/ble_hs.h"
#include "host/util/util.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"

#define MAX_SVCS	8
#define MAX_CHRS	8	/* in a service: btshare's limit */
#define MAX_CONNS	8

struct ble_hs_cfg ble_hs_cfg;

struct svc {
	const struct ble_gatt_svc_def *def;
	struct bts_item *item;
	unsigned n;
	unsigned char uuid[16];
	unsigned char chr_uuid[MAX_CHRS][16];
	struct bts_chrc chrcs[MAX_CHRS];
	uint16_t handle[MAX_CHRS];
};

struct conn {
	int used;
	uint16_t handle;
	ble_addr_t addr;
	int encrypted;
	uint8_t notify[MAX_SVCS][MAX_CHRS];
};

static struct bts *bts;
static struct svc svcs[MAX_SVCS];
static unsigned n_svcs;
static struct conn conns[MAX_CONNS];
static uint16_t next_handle = 1;
static int synced, stopping;
static char device_name[32] = "nimble";
static void (*host_task)(void *);

static struct {
	uint8_t data[31], rsp[31];
	unsigned data_len, rsp_len;
	int discoverable;
	struct bts_item *item;
	ble_gap_event_fn *cb;
	void *arg;
	int64_t until;	/* 0: for ever */
} adv;

static struct {
	struct bts_item *item;
	ble_gap_event_fn *cb;
	void *arg;
	int64_t until;
} disc;

static struct bts_item *pairing;

static int64_t now_ms(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

/* ---- addresses and UUIDs: NimBLE keeps both with the last byte first ---- */

static void addr_from(ble_addr_t *out, const char *address, int random)
{
	unsigned b[6] = { 0 };
	int i;

	sscanf(address, "%x:%x:%x:%x:%x:%x", &b[5], &b[4], &b[3], &b[2], &b[1], &b[0]);
	for (i = 0; i < 6; i++)
		out->val[i] = (uint8_t)b[i];
	out->type = random ? BLE_ADDR_RANDOM : BLE_ADDR_PUBLIC;
}

static void addr_str(char out[18], const ble_addr_t *a)
{
	snprintf(out, 18, "%02X:%02X:%02X:%02X:%02X:%02X", a->val[5], a->val[4], a->val[3], a->val[2], a->val[1], a->val[0]);
}

/* A UUID as btshare takes it: 2 or 16 bytes, as it is written. The length. */
static unsigned uuid_written(unsigned char out[16], const ble_uuid_t *u)
{
	int i;

	if (u->type == BLE_UUID_TYPE_16) {
		uint16_t v = BLE_UUID16(u)->value;

		out[0] = (unsigned char)(v >> 8);
		out[1] = (unsigned char)v;
		return 2;
	}
	if (u->type == BLE_UUID_TYPE_128) {
		for (i = 0; i < 16; i++)
			out[i] = BLE_UUID128(u)->value[15 - i];
		return 16;
	}
	return 0;	/* 32 bits: not used for services in practice */
}

int ble_uuid_cmp(const ble_uuid_t *a, const ble_uuid_t *b)
{
	if (a->type != b->type)
		return (int)a->type - (int)b->type;
	switch (a->type) {
	case BLE_UUID_TYPE_16:
		return (int)BLE_UUID16(a)->value - (int)BLE_UUID16(b)->value;
	case BLE_UUID_TYPE_32:
		return BLE_UUID32(a)->value < BLE_UUID32(b)->value ? -1 : BLE_UUID32(a)->value > BLE_UUID32(b)->value;
	default:
		return memcmp(BLE_UUID128(a)->value, BLE_UUID128(b)->value, 16);
	}
}

char *ble_uuid_to_str(const ble_uuid_t *u, char *dst)
{
	const uint8_t *v;

	switch (u->type) {
	case BLE_UUID_TYPE_16:
		sprintf(dst, "0x%04x", BLE_UUID16(u)->value);
		break;
	case BLE_UUID_TYPE_32:
		sprintf(dst, "0x%08x", (unsigned)BLE_UUID32(u)->value);
		break;
	case BLE_UUID_TYPE_128:
		v = BLE_UUID128(u)->value;
		sprintf(dst, "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x", v[15], v[14], v[13], v[12],
			v[11], v[10], v[9], v[8], v[7], v[6], v[5], v[4], v[3], v[2], v[1], v[0]);
		break;
	default:
		dst[0] = 0;
	}
	return dst;
}

uint16_t ble_uuid_u16(const ble_uuid_t *u)
{
	return u->type == BLE_UUID_TYPE_16 ? BLE_UUID16(u)->value : 0;
}

/* ---- connections: btshare knows devices by address, NimBLE by a number ---- */

static struct conn *conn_by_handle(uint16_t handle)
{
	int i;

	for (i = 0; i < MAX_CONNS; i++)
		if (conns[i].used && conns[i].handle == handle)
			return &conns[i];
	return NULL;
}

static struct conn *conn_of(const struct bts_peer *peer, int make)
{
	ble_addr_t a;
	int i;

	addr_from(&a, peer->address, peer->random);
	for (i = 0; i < MAX_CONNS; i++)
		if (conns[i].used && !memcmp(conns[i].addr.val, a.val, 6))
			return &conns[i];
	if (!make)
		return NULL;
	for (i = 0; i < MAX_CONNS; i++)
		if (!conns[i].used) {
			memset(&conns[i], 0, sizeof(conns[i]));
			conns[i].used = 1;
			conns[i].handle = next_handle++;
			conns[i].addr = a;
			return &conns[i];
		}
	return NULL;
}

static void own_addr(ble_addr_t *out)
{
	addr_from(out, bts ? bts_adapter(bts) : "00:00:00:00:00:00", 0);
}

static void describe(const struct conn *c, struct ble_gap_conn_desc *d)
{
	memset(d, 0, sizeof(*d));
	d->conn_handle = c->handle;
	d->peer_id_addr = d->peer_ota_addr = c->addr;
	own_addr(&d->our_id_addr);
	d->our_ota_addr = d->our_id_addr;
	d->role = BLE_GAP_ROLE_SLAVE;
	d->sec_state.encrypted = c->encrypted ? 1 : 0;
	d->sec_state.bonded = c->encrypted ? 1 : 0;
	d->sec_state.key_size = c->encrypted ? 16 : 0;
}

int ble_gap_conn_find(uint16_t handle, struct ble_gap_conn_desc *out)
{
	struct conn *c = conn_by_handle(handle);

	if (!c)
		return BLE_HS_ENOTCONN;
	if (out)
		describe(c, out);
	return 0;
}

int ble_gap_conn_find_by_addr(const ble_addr_t *addr, struct ble_gap_conn_desc *out)
{
	int i;

	for (i = 0; i < MAX_CONNS; i++)
		if (conns[i].used && !memcmp(conns[i].addr.val, addr->val, 6)) {
			if (out)
				describe(&conns[i], out);
			return 0;
		}
	return BLE_HS_ENOTCONN;
}

/* btshare does not end a link: other programs may be using it. */
int ble_gap_terminate(uint16_t conn_handle, uint8_t hci_reason)
{
	(void)hci_reason;
	return conn_by_handle(conn_handle) ? BLE_HS_ENOTSUP : BLE_HS_ENOTCONN;
}

uint16_t ble_att_mtu(uint16_t conn_handle)
{
	return conn_by_handle(conn_handle) ? 23 : 0;	/* what every link can carry: the real size is not told */
}

int ble_att_set_preferred_mtu(uint16_t mtu)
{
	(void)mtu;
	return 0;
}

static void event(ble_gap_event_fn *cb, void *arg, struct ble_gap_event *ev)
{
	if (cb)
		cb(ev, arg);
}

/* ---- advertising ---- */

static int put(uint8_t *buf, unsigned *len, uint8_t type, const void *value, unsigned n)
{
	if (*len + 2 + n > 31)
		return BLE_HS_EMSGSIZE;
	buf[(*len)++] = (uint8_t)(n + 1);
	buf[(*len)++] = type;
	memcpy(buf + *len, value, n);
	*len += n;
	return 0;
}

/* The fields as they go on air. The flags are btshare's to add, which it does for "discoverable". */
static int fields_to(uint8_t *buf, unsigned *len, const struct ble_hs_adv_fields *f)
{
	uint8_t tmp[31];
	int i, rc = 0;

	*len = 0;
	if (f->num_uuids16 && f->num_uuids16 * 2 <= 28) {
		for (i = 0; i < f->num_uuids16; i++) {
			tmp[i * 2] = (uint8_t)f->uuids16[i].value;
			tmp[i * 2 + 1] = (uint8_t)(f->uuids16[i].value >> 8);
		}
		rc |= put(buf, len, f->uuids16_is_complete ? 0x03 : 0x02, tmp, (unsigned)f->num_uuids16 * 2);
	}
	if (f->num_uuids32 && f->num_uuids32 * 4 <= 28) {
		for (i = 0; i < f->num_uuids32; i++) {
			uint32_t v = f->uuids32[i].value;

			tmp[i * 4] = (uint8_t)v, tmp[i * 4 + 1] = (uint8_t)(v >> 8);
			tmp[i * 4 + 2] = (uint8_t)(v >> 16), tmp[i * 4 + 3] = (uint8_t)(v >> 24);
		}
		rc |= put(buf, len, f->uuids32_is_complete ? 0x05 : 0x04, tmp, (unsigned)f->num_uuids32 * 4);
	}
	if (f->num_uuids128 == 1)
		rc |= put(buf, len, f->uuids128_is_complete ? 0x07 : 0x06, f->uuids128[0].value, 16);
	if (f->name && f->name_len)
		rc |= put(buf, len, f->name_is_complete ? 0x09 : 0x08, f->name, f->name_len);
	if (f->tx_pwr_lvl_is_present) {
		tmp[0] = f->tx_pwr_lvl == BLE_HS_ADV_TX_PWR_LVL_AUTO ? 0 : (uint8_t)f->tx_pwr_lvl;
		rc |= put(buf, len, 0x0a, tmp, 1);
	}
	if (f->svc_data_uuid16 && f->svc_data_uuid16_len)
		rc |= put(buf, len, 0x16, f->svc_data_uuid16, f->svc_data_uuid16_len);
	if (f->appearance_is_present) {
		tmp[0] = (uint8_t)f->appearance, tmp[1] = (uint8_t)(f->appearance >> 8);
		rc |= put(buf, len, 0x19, tmp, 2);
	}
	if (f->mfg_data && f->mfg_data_len)
		rc |= put(buf, len, 0xff, f->mfg_data, f->mfg_data_len);
	return rc ? BLE_HS_EMSGSIZE : 0;
}

/* Data that the program made itself: without its flags field, which btshare adds. */
static int raw_to(uint8_t *buf, unsigned *len, const uint8_t *data, int n)
{
	int at = 0;

	*len = 0;
	while (at + 1 < n && data[at]) {
		int l = data[at];

		if (at + 1 + l > n)
			return BLE_HS_EINVAL;
		if (data[at + 1] != 0x01) {
			if (*len + 1 + (unsigned)l > 31)
				return BLE_HS_EMSGSIZE;
			memcpy(buf + *len, data + at, (size_t)l + 1);
			*len += (unsigned)l + 1;
		}
		at += 1 + l;
	}
	return 0;
}

int ble_gap_adv_set_fields(const struct ble_hs_adv_fields *f)
{
	return fields_to(adv.data, &adv.data_len, f);
}

int ble_gap_adv_rsp_set_fields(const struct ble_hs_adv_fields *f)
{
	return fields_to(adv.rsp, &adv.rsp_len, f);
}

int ble_gap_adv_set_data(const uint8_t *data, int data_len)
{
	return raw_to(adv.data, &adv.data_len, data, data_len);
}

int ble_gap_adv_rsp_set_data(const uint8_t *data, int data_len)
{
	return raw_to(adv.rsp, &adv.rsp_len, data, data_len);
}

int ble_gap_adv_active(void)
{
	return adv.item != NULL;
}

int ble_gap_adv_stop(void)
{
	if (!adv.item)
		return BLE_HS_EALREADY;
	bts_remove(adv.item);
	adv.item = NULL;
	return 0;
}

int ble_gap_adv_start(uint8_t own_addr_type, const ble_addr_t *direct_addr, int32_t duration_ms,
		      const struct ble_gap_adv_params *p, ble_gap_event_fn *cb, void *cb_arg)
{
	struct bts_spec spec = { .kind = BTS_ADVERT };

	(void)own_addr_type;
	if (!bts)
		return BLE_HS_EDISABLED;
	if (direct_addr)
		return BLE_HS_ENOTSUP;
	if (adv.item)
		return BLE_HS_EALREADY;
	spec.advert.data = adv.data;
	spec.advert.data_len = adv.data_len;
	spec.advert.scan_rsp = adv.rsp_len ? adv.rsp : NULL;
	spec.advert.scan_rsp_len = adv.rsp_len;
	spec.advert.connectable = p->conn_mode != BLE_GAP_CONN_MODE_NON;
	spec.advert.discoverable = p->disc_mode != BLE_GAP_DISC_MODE_NON;
	if (spec.advert.discoverable && adv.data_len > 28)
		return BLE_HS_EMSGSIZE;
	spec.advert.min_ms = p->itvl_min * 5u / 8;	/* in units of 0.625 ms */
	spec.advert.max_ms = p->itvl_max * 5u / 8;
	adv.item = bts_add(bts, &spec);
	if (!adv.item)
		return errno == EBUSY ? BLE_HS_EBUSY : BLE_HS_EUNKNOWN;
	adv.cb = cb;
	adv.arg = cb_arg;
	adv.until = duration_ms == BLE_HS_FOREVER || duration_ms <= 0 ? 0 : now_ms() + duration_ms;
	return 0;
}

/* ---- scanning ---- */

static void found(struct bts_item *item, const struct bts_found *dev, void *user)
{
	struct ble_gap_event ev = { .type = BLE_GAP_EVENT_DISC };

	(void)item;
	(void)user;
	ev.disc.event_type = dev->connectable ? BLE_HCI_ADV_RPT_EVTYPE_ADV_IND : BLE_HCI_ADV_RPT_EVTYPE_NONCONN_IND;
	ev.disc.length_data = (uint8_t)(dev->data_len > 255 ? 255 : dev->data_len);	/* NimBLE's field is one byte */
	ev.disc.data = dev->data;
	ev.disc.rssi = (int8_t)dev->rssi;
	addr_from(&ev.disc.addr, dev->address, dev->random);
	event(disc.cb, disc.arg, &ev);
}

int ble_gap_disc_active(void)
{
	return disc.item != NULL;
}

int ble_gap_disc_cancel(void)
{
	if (!disc.item)
		return BLE_HS_EALREADY;
	bts_remove(disc.item);
	disc.item = NULL;
	return 0;
}

int ble_gap_disc(uint8_t own_addr_type, int32_t duration_ms, const struct ble_gap_disc_params *p, ble_gap_event_fn *cb,
		 void *cb_arg)
{
	struct bts_spec spec = { .kind = BTS_SCAN };

	(void)own_addr_type;
	if (!bts)
		return BLE_HS_EDISABLED;
	if (disc.item)
		return BLE_HS_EALREADY;
	spec.scan.active = !p->passive;
	spec.scan.repeat_ms = p->filter_duplicates ? 0 : 1000;
	spec.scan.found = found;
	disc.cb = cb;
	disc.arg = cb_arg;
	disc.item = bts_add(bts, &spec);
	if (!disc.item)
		return BLE_HS_EUNKNOWN;
	disc.until = duration_ms == BLE_HS_FOREVER || duration_ms <= 0 ? 0 : now_ms() + duration_ms;
	return 0;
}

/* ---- the GATT server ---- */

int ble_gatts_count_cfg(const struct ble_gatt_svc_def *defs)
{
	(void)defs;
	return 0;	/* NimBLE sizes its pools with this: nothing to size here */
}

int ble_gatts_add_svcs(const struct ble_gatt_svc_def *defs)
{
	for (; defs && defs->type != BLE_GATT_SVC_TYPE_END; defs++) {
		if (n_svcs == MAX_SVCS)
			return BLE_HS_ENOMEM;
		svcs[n_svcs++].def = defs;
	}
	return 0;
}

static struct svc *svc_of(struct bts_item *item)
{
	unsigned i;

	for (i = 0; i < n_svcs; i++)
		if (svcs[i].item == item)
			return &svcs[i];
	return NULL;
}

static int by_handle(uint16_t val_handle, struct svc **s, unsigned *chr)
{
	unsigned i, k;

	for (i = 0; i < n_svcs; i++)
		for (k = 0; k < svcs[i].n; k++)
			if (svcs[i].item && svcs[i].handle[k] == val_handle) {
				*s = &svcs[i];
				*chr = k;
				return 0;
			}
	return -1;
}

static int on_read(struct bts_item *item, unsigned chr, const struct bts_peer *peer, unsigned char *out, void *user)
{
	struct svc *s = svc_of(item);
	struct conn *c = peer ? conn_of(peer, 1) : NULL;
	struct ble_gatt_access_ctxt ctxt = { .op = BLE_GATT_ACCESS_OP_READ_CHR };
	const struct ble_gatt_chr_def *def;
	int n = -1;

	(void)user;
	if (!s || chr >= s->n)
		return -1;
	def = &s->def->characteristics[chr];
	if (c && s->chrcs[chr].encrypted)
		c->encrypted = 1;	/* btshare lets only an encrypted link come this far */
	ctxt.chr = def;
	ctxt.om = ble_hs_mbuf_att_pkt();
	if (!ctxt.om)
		return -1;
	if (def->access_cb(c ? c->handle : BLE_HS_CONN_HANDLE_NONE, s->handle[chr], &ctxt, def->arg) == 0 && ctxt.om->om_len <= 512) {
		n = ctxt.om->om_len;
		memcpy(out, ctxt.om->om_data, (size_t)n);
	}
	os_mbuf_free_chain(ctxt.om);
	return n;
}

static int on_write(struct bts_item *item, unsigned chr, const struct bts_peer *peer, const unsigned char *data, unsigned len,
		    void *user)
{
	struct svc *s = svc_of(item);
	struct conn *c = conn_of(peer, 1);
	struct ble_gatt_access_ctxt ctxt = { .op = BLE_GATT_ACCESS_OP_WRITE_CHR };
	const struct ble_gatt_chr_def *def;
	int rc;

	(void)user;
	if (!s || chr >= s->n)
		return -1;
	def = &s->def->characteristics[chr];
	if (c && s->chrcs[chr].encrypted)
		c->encrypted = 1;
	ctxt.chr = def;
	ctxt.om = ble_hs_mbuf_from_flat(data, (uint16_t)len);
	if (!ctxt.om)
		return -1;
	rc = def->access_cb(c ? c->handle : BLE_HS_CONN_HANDLE_NONE, s->handle[chr], &ctxt, def->arg);
	os_mbuf_free_chain(ctxt.om);
	return rc == 0 ? 0 : -1;
}

static void on_subscribed(struct bts_item *item, unsigned chr, const struct bts_peer *peer, int on, void *user)
{
	struct svc *s = svc_of(item);
	struct conn *c = conn_of(peer, 1);
	struct ble_gap_event ev = { .type = BLE_GAP_EVENT_SUBSCRIBE };
	int indicate;

	(void)user;
	if (!s || !c || chr >= s->n)
		return;
	/* a characteristic that only indicates is offered as one that notifies: say it the program's way */
	indicate = !(s->def->characteristics[chr].flags & BLE_GATT_CHR_F_NOTIFY);
	ev.subscribe.conn_handle = c->handle;
	ev.subscribe.attr_handle = s->handle[chr];
	ev.subscribe.reason = BLE_GAP_SUBSCRIBE_REASON_WRITE;
	if (indicate) {
		ev.subscribe.prev_indicate = c->notify[s - svcs][chr];
		ev.subscribe.cur_indicate = on ? 1 : 0;
	} else {
		ev.subscribe.prev_notify = c->notify[s - svcs][chr];
		ev.subscribe.cur_notify = on ? 1 : 0;
	}
	c->notify[s - svcs][chr] = on ? 1 : 0;
	event(adv.cb, adv.arg, &ev);
}

/* Register what ble_gatts_add_svcs() was given, and tell the program its handles. */
static int start_services(void)
{
	unsigned i, k;

	for (i = 0; i < n_svcs; i++) {
		struct svc *s = &svcs[i];
		struct bts_spec spec = { .kind = BTS_GATT_SERVICE };
		struct ble_gatt_register_ctxt reg;
		const struct ble_gatt_chr_def *c = s->def->characteristics;

		if (s->def->type != BLE_GATT_SVC_TYPE_PRIMARY)
			continue;	/* a secondary service is only there to be included, which is not done */
		if (s->item)
			continue;	/* added by an earlier nimble_port_run(): a program may stop and run again */
		spec.gatt.uuid_len = uuid_written(s->uuid, s->def->uuid);
		spec.gatt.uuid = s->uuid;
		for (s->n = 0; c && c->uuid; c++, s->n++) {
			struct bts_chrc *out = &s->chrcs[s->n];

			if (s->n == MAX_CHRS)
				return BLE_HS_ENOMEM;
			out->uuid_len = uuid_written(s->chr_uuid[s->n], c->uuid);
			out->uuid = s->chr_uuid[s->n];
			out->properties = c->flags & (BTS_CHRC_READ | BTS_CHRC_WRITE_NO_ANSWER | BTS_CHRC_WRITE | BTS_CHRC_NOTIFY);
			if (c->flags & BLE_GATT_CHR_F_INDICATE)
				out->properties |= BTS_CHRC_NOTIFY;
			out->encrypted = (c->flags & (BLE_GATT_CHR_F_READ_ENC | BLE_GATT_CHR_F_READ_AUTHEN | BLE_GATT_CHR_F_WRITE_ENC |
						      BLE_GATT_CHR_F_WRITE_AUTHEN)) != 0;
		}
		spec.gatt.chrcs = s->chrcs;
		spec.gatt.n_chrcs = s->n;
		spec.gatt.read = on_read;
		spec.gatt.write = on_write;
		spec.gatt.subscribed = on_subscribed;
		s->item = bts_add(bts, &spec);
		if (!s->item) {
			fprintf(stderr, "nimble on btshare: a service was not added: %s\n", bts_why());
			return BLE_HS_EUNKNOWN;
		}
		for (k = 0; k < s->n; k++) {
			s->handle[k] = (uint16_t)bts_gatt_handle(s->item, k);
			if (s->def->characteristics[k].val_handle)
				*s->def->characteristics[k].val_handle = s->handle[k];
		}
		if (!ble_hs_cfg.gatts_register_cb)
			continue;
		memset(&reg, 0, sizeof(reg));
		reg.op = BLE_GATT_REGISTER_OP_SVC;
		/* two before its first characteristic's value: asked of the library, since a service may have no characteristic */
		reg.svc.handle = (uint16_t)(bts_gatt_handle(s->item, 0) - 2);
		reg.svc.svc_def = s->def;
		ble_hs_cfg.gatts_register_cb(&reg, ble_hs_cfg.gatts_register_arg);
		for (k = 0; k < s->n; k++) {
			memset(&reg, 0, sizeof(reg));
			reg.op = BLE_GATT_REGISTER_OP_CHR;
			reg.chr.def_handle = (uint16_t)(s->handle[k] - 1);
			reg.chr.val_handle = s->handle[k];
			reg.chr.chr_def = &s->def->characteristics[k];
			reg.chr.svc_def = s->def;
			ble_hs_cfg.gatts_register_cb(&reg, ble_hs_cfg.gatts_register_arg);
		}
	}
	return 0;
}

/* A new value goes to every device that subscribed: btshare does not send to one device alone. */
int ble_gatts_notify_custom(uint16_t conn_handle, uint16_t val_handle, struct os_mbuf *om)
{
	struct svc *s;
	unsigned chr;
	int rc;

	(void)conn_handle;
	if (by_handle(val_handle, &s, &chr) != 0) {
		os_mbuf_free_chain(om);
		return BLE_HS_ENOENT;
	}
	rc = bts_notify(s->item, chr, om->om_data, om->om_len) == 0 ? 0 : BLE_HS_EUNKNOWN;
	os_mbuf_free_chain(om);
	return rc;
}

int ble_gatts_indicate_custom(uint16_t conn_handle, uint16_t val_handle, struct os_mbuf *om)
{
	return ble_gatts_notify_custom(conn_handle, val_handle, om);
}

/* The value comes from the program's own access function, as in NimBLE. */
int ble_gatts_notify(uint16_t conn_handle, uint16_t val_handle)
{
	unsigned char value[512];
	struct svc *s;
	unsigned chr;
	int n;

	(void)conn_handle;
	if (by_handle(val_handle, &s, &chr) != 0)
		return BLE_HS_ENOENT;
	n = on_read(s->item, chr, NULL, value, NULL);
	if (n < 0)
		return BLE_HS_EAPP;
	return bts_notify(s->item, chr, value, (unsigned)n) == 0 ? 0 : BLE_HS_EUNKNOWN;
}

int ble_gatts_indicate(uint16_t conn_handle, uint16_t val_handle)
{
	return ble_gatts_notify(conn_handle, val_handle);
}

void ble_gatts_chr_updated(uint16_t val_handle)
{
	ble_gatts_notify(BLE_HS_CONN_HANDLE_NONE, val_handle);
}

/* ---- the services NimBLE brings itself ---- */

/* The device's name and the GATT service are served by whichever program serves GATT on the adapter. */
void ble_svc_gap_init(void)
{
}

void ble_svc_gatt_init(void)
{
}

int ble_svc_gap_device_name_set(const char *name)
{
	snprintf(device_name, sizeof(device_name), "%s", name);
	return 0;
}

const char *ble_svc_gap_device_name(void)
{
	return device_name;
}

int ble_svc_gap_device_appearance_set(uint16_t appearance)
{
	(void)appearance;
	return 0;
}

/* ---- identity, and the bonds: the adapter has its address, and btshare keeps the keys ---- */

int ble_hs_util_ensure_addr(int prefer_random)
{
	(void)prefer_random;
	return 0;
}

int ble_hs_id_infer_auto(int privacy, uint8_t *out_addr_type)
{
	(void)privacy;
	*out_addr_type = BLE_OWN_ADDR_PUBLIC;
	return 0;
}

int ble_hs_id_copy_addr(uint8_t id_addr_type, uint8_t *out_id_addr, int *out_is_nrpa)
{
	ble_addr_t a;

	if (id_addr_type != BLE_ADDR_PUBLIC || !bts)
		return BLE_HS_ENOADDR;
	own_addr(&a);
	if (out_id_addr)
		memcpy(out_id_addr, a.val, 6);
	if (out_is_nrpa)
		*out_is_nrpa = 0;
	return 0;
}

void ble_store_config_init(void)
{
}

int ble_store_util_status_rr(struct ble_store_status_event *ev, void *arg)
{
	(void)ev;
	(void)arg;
	return 0;
}

int ble_store_util_delete_peer(const ble_addr_t *peer_id_addr)
{
	char address[18];

	addr_str(address, peer_id_addr);
	return bts && bts_forget(bts, address) == 0 ? 0 : BLE_HS_ENOENT;
}

/* A device pairs when it wants to, through the window that is opened at the start. */
int ble_gap_security_initiate(uint16_t conn_handle)
{
	return conn_by_handle(conn_handle) ? BLE_HS_ENOTSUP : BLE_HS_ENOTCONN;
}

/* Pairing on a shared adapter is "just works": no number is shown, asked for or compared. */
int ble_sm_inject_io(uint16_t conn_handle, struct ble_sm_io *pkey)
{
	(void)conn_handle;
	(void)pkey;
	return BLE_HS_ENOTSUP;
}

static void on_paired(struct bts_item *item, const struct bts_peer *peer, int ok, void *user)
{
	struct conn *c = conn_of(peer, 1);
	struct ble_gap_event ev = { .type = BLE_GAP_EVENT_ENC_CHANGE };

	(void)item;
	(void)user;
	if (!c)
		return;
	c->encrypted = ok;
	ev.enc_change.status = ok ? 0 : BLE_HS_EAUTHEN;
	ev.enc_change.conn_handle = c->handle;
	event(adv.cb, adv.arg, &ev);
}

/* ---- the host ---- */

static void on_link(struct bts *b, const struct bts_peer *peer, int up, void *user)
{
	struct ble_gap_event ev;
	struct conn *c;

	(void)b;
	(void)user;
	memset(&ev, 0, sizeof(ev));
	if (up) {
		if (!adv.item || conn_of(peer, 0))
			return;	/* not through this program's advertisement */
		c = conn_of(peer, 1);
		if (!c)
			return;
		/* as in NimBLE, the advertising ends with the connection: the program starts it again */
		bts_remove(adv.item);
		adv.item = NULL;
		ev.type = BLE_GAP_EVENT_CONNECT;
		ev.connect.conn_handle = c->handle;
		event(adv.cb, adv.arg, &ev);
		return;
	}
	c = conn_of(peer, 0);
	if (!c)
		return;
	ev.type = BLE_GAP_EVENT_DISCONNECT;
	ev.disconnect.reason = BLE_HS_HCI_ERR(BLE_ERR_REM_USER_CONN_TERM);
	describe(c, &ev.disconnect.conn);
	c->used = 0;
	event(adv.cb, adv.arg, &ev);
}

static const struct bts_events events = { .link = on_link };

/* The name that the other programs on the adapter know this one by. */
static void share_name(char out[33])
{
	const char *from = getenv("BTSHARE_NAME");
	unsigned n = 0;

	extern char *program_invocation_short_name;
	if (!from || !*from)
		from = program_invocation_short_name;
	for (; *from && n < 32; from++)
		if (isalnum((unsigned char)*from) || *from == '_' || *from == '-')
			out[n++] = *from;
	if (!n)
		out[n++] = 'n';
	out[n] = 0;
}

esp_err_t nimble_port_init(void)
{
	struct bts_config config = { .events = &events };
	char name[33];

	share_name(name);
	config.name = name;
	config.adapter = getenv("BTSHARE_ADAPTER");
	bts = bts_join(&config);
	if (!bts) {
		fprintf(stderr, "nimble on btshare: %s\n", bts_why());
		return ESP_FAIL;
	}
	return ESP_OK;
}

esp_err_t nimble_port_deinit(void)
{
	if (bts)
		bts_leave(bts);
	bts = NULL;
	n_svcs = 0;
	memset(svcs, 0, sizeof(svcs));	/* their items went with the adapter: a later start adds them anew */
	synced = 0;
	memset(&adv, 0, sizeof(adv));
	memset(&disc, 0, sizeof(disc));
	memset(conns, 0, sizeof(conns));
	pairing = NULL;
	return ESP_OK;
}

int ble_hs_synced(void)
{
	return synced;
}

int nimble_port_stop(void)
{
	stopping = 1;
	return 0;
}

static int wants_pairing(void)
{
	unsigned i, k;

	if (ble_hs_cfg.sm_bonding)
		return 1;
	for (i = 0; i < n_svcs; i++)
		for (k = 0; k < svcs[i].n; k++)
			if (svcs[i].chrcs[k].encrypted)
				return 1;
	return 0;
}

void nimble_port_run(void)
{
	if (!bts)
		return;
	if (start_services() != 0) {
		if (ble_hs_cfg.reset_cb)
			ble_hs_cfg.reset_cb(BLE_HS_EUNKNOWN);
		return;
	}
	if (wants_pairing() && !pairing) {	/* not a second one when the program runs again */
		struct bts_spec spec = { .kind = BTS_PAIRING };

		spec.pairing.paired = on_paired;
		pairing = bts_add(bts, &spec);
		if (!pairing)
			fprintf(stderr, "nimble on btshare: devices cannot pair now: %s\n", bts_why());
	}
	synced = 1;
	stopping = 0;	/* before the program is told: it may stop from there */
	if (ble_hs_cfg.sync_cb)
		ble_hs_cfg.sync_cb();
	while (!stopping) {
		struct pollfd p = { .fd = bts_fd(bts), .events = POLLIN };
		struct ble_gap_event ev;
		int64_t now = now_ms(), wait = 1000;

		if (adv.item && adv.until && adv.until - now < wait)
			wait = adv.until - now;
		if (disc.item && disc.until && disc.until - now < wait)
			wait = disc.until - now;
		poll(&p, 1, wait < 0 ? 0 : (int)wait);
		if (bts_dispatch(bts) != 0) {
			if (ble_hs_cfg.reset_cb)
				ble_hs_cfg.reset_cb(BLE_HS_ETIMEOUT_HCI);
			break;
		}
		now = now_ms();
		memset(&ev, 0, sizeof(ev));
		if (adv.item && adv.until && now >= adv.until) {
			bts_remove(adv.item);
			adv.item = NULL;
			ev.type = BLE_GAP_EVENT_ADV_COMPLETE;
			ev.adv_complete.reason = BLE_HS_ETIMEOUT;
			event(adv.cb, adv.arg, &ev);
		}
		if (disc.item && disc.until && now >= disc.until) {
			bts_remove(disc.item);
			disc.item = NULL;
			ev.type = BLE_GAP_EVENT_DISC_COMPLETE;
			ev.disc_complete.reason = 0;
			event(disc.cb, disc.arg, &ev);
		}
	}
	synced = 0;
}

/* ---- the ESP32's start: app_main(), and the task the host runs in ---- */

void nimble_port_freertos_init(void (*task)(void *param))
{
	host_task = task;	/* run by main() below, once app_main() has returned */
}

void nimble_port_freertos_deinit(void)
{
}

void app_main(void);

__attribute__((weak)) int main(void)
{
	setvbuf(stdout, NULL, _IOLBF, 0);
	app_main();
	if (host_task)
		host_task(NULL);
	nimble_port_deinit();
	return 0;
}
