// SPDX-License-Identifier: BSD-2-Clause
/*
 * ESP-IDF's Bluedroid API on btshare: the functions that a program for Bluedroid calls, done
 * with an adapter that is shared. It is compiled against ESP-IDF's own headers, so a program
 * needs no changes.
 *
 * What is here is the LE peripheral: advertising, a GATT server, pairing, and scanning. See the
 * README for what is not, and for where a shared adapter behaves otherwise than an ESP32's own.
 *
 * Bluedroid answers through events, from a task of its own. Here there is one thread: an event
 * waits in a queue and is given from the loop that main() runs after app_main().
 */
#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "btshare.h"
#include "btshare_esp.h"

#include "esp_bt.h"
#include "esp_bt_defs.h"
#include "esp_bt_device.h"
#include "esp_bt_main.h"
#include "esp_gap_ble_api.h"
#include "esp_gatt_common_api.h"
#include "esp_gatts_api.h"
#include "freertos/task.h"

#define MAX_APPS	8
#define MAX_SVCS	8
#define MAX_CHRS	8	/* in a service: btshare's limit */
#define MAX_ATTRS	96
#define MAX_CONNS	8
#define MAX_EVENTS	64
#define FIRST_HANDLE	40	/* where Bluedroid's own first service lands */

enum attr_kind { A_SERVICE, A_DECL, A_VALUE, A_DESCR };

/* The table as the program sees it: its handles are ours to give, and are not the ones on air. */
struct attr {
	enum attr_kind kind;
	uint16_t handle;
	int svc, chr;		/* which service, and which of its characteristics */
	esp_bt_uuid_t uuid;
	uint16_t perm;
	uint8_t props;
	int auto_rsp;
	uint8_t *value;
	uint16_t len, max;
};

struct svc {
	int used, started, dirty;
	esp_gatt_if_t gatts_if;
	esp_bt_uuid_t uuid;
	struct bts_item *item;
	unsigned n;		/* characteristics */
	uint16_t value_attr[MAX_CHRS];	/* index in attrs[] */
	unsigned char w_uuid[16], w_chr[MAX_CHRS][16];
	struct bts_chrc chrcs[MAX_CHRS];
	uint16_t next;		/* the next free handle of the ones kept for this service */
	uint16_t end;
};

struct conn {
	int used;
	uint16_t id;
	esp_bd_addr_t bda;
	int random;
};

struct queued {
	int gap;
	int event;
	esp_gatt_if_t gatts_if;
	union {
		esp_ble_gap_cb_param_t gap_param;
		esp_ble_gatts_cb_param_t gatts_param;
	};
};

static struct bts *bts;
static int inited, enabled, controller;
static esp_gap_ble_cb_t gap_cb;
static esp_gatts_cb_t gatts_cb;
static struct { int used; uint16_t app_id; } apps[MAX_APPS];
static struct attr attrs[MAX_ATTRS];
static unsigned n_attrs;
static uint16_t next_handle = FIRST_HANDLE;
static struct svc svcs[MAX_SVCS];
static struct conn conns[MAX_CONNS];
static uint16_t next_conn;
static struct queued queue[MAX_EVENTS];
static unsigned q_head, q_len;
static char device_name[32] = "ESP32";
static uint32_t next_trans = 1;

static struct {
	uint8_t data[31], rsp[31];
	unsigned data_len, rsp_len;
	int discoverable;
	struct bts_item *item;
} adv;

static struct {
	esp_ble_scan_params_t params;
	struct bts_item *item;
	long long until;
} scan;

static struct bts_item *pairing;
static int wants_bonding;

/* the answer of esp_ble_gatts_send_response(), while a read or write is given to the program */
static struct {
	int waiting, answered;
	uint32_t trans_id;
	esp_gatt_status_t status;
	uint8_t value[512];
	uint16_t len;
} rsp;

/* ---- events ---- */

static struct queued *enqueue(int gap, int event, esp_gatt_if_t gatts_if)
{
	struct queued *q;

	if (q_len == MAX_EVENTS) {
		fprintf(stderr, "bluedroid on btshare: too many events waiting, one is lost\n");
		return NULL;
	}
	q = &queue[(q_head + q_len++) % MAX_EVENTS];
	memset(q, 0, sizeof(*q));
	q->gap = gap;
	q->event = event;
	q->gatts_if = gatts_if;
	return q;
}

static esp_ble_gap_cb_param_t *gap_event(int event)
{
	static esp_ble_gap_cb_param_t lost;
	struct queued *q = enqueue(1, event, 0);

	return q ? &q->gap_param : &lost;
}

static esp_ble_gatts_cb_param_t *gatts_event(int event, esp_gatt_if_t gatts_if)
{
	static esp_ble_gatts_cb_param_t lost;
	struct queued *q = enqueue(0, event, gatts_if);

	return q ? &q->gatts_param : &lost;
}

static void deliver(void)
{
	while (q_len) {
		struct queued q = queue[q_head];

		q_head = (q_head + 1) % MAX_EVENTS;
		q_len--;
		if (q.gap) {
			if (gap_cb)
				gap_cb((esp_gap_ble_cb_event_t)q.event, &q.gap_param);
		} else {
			if (gatts_cb)
				gatts_cb((esp_gatts_cb_event_t)q.event, q.gatts_if, &q.gatts_param);
			if (q.event == ESP_GATTS_CREAT_ATTR_TAB_EVT)	/* the handles were made for this event, as the stack's own are */
				free(q.gatts_param.add_attr_tab.handles);
		}
	}
}

/* ---- addresses and UUIDs ---- */

static void bda_from(esp_bd_addr_t out, const char *address)
{
	unsigned b[6] = { 0 };
	int i;

	sscanf(address, "%x:%x:%x:%x:%x:%x", &b[0], &b[1], &b[2], &b[3], &b[4], &b[5]);
	for (i = 0; i < 6; i++)
		out[i] = (uint8_t)b[i];
}

static void bda_str(char out[18], const esp_bd_addr_t a)
{
	snprintf(out, 18, "%02X:%02X:%02X:%02X:%02X:%02X", a[0], a[1], a[2], a[3], a[4], a[5]);
}

/* A UUID as btshare takes it: 2 or 16 bytes, as it is written. The length. */
static unsigned uuid_written(unsigned char out[16], const esp_bt_uuid_t *u)
{
	int i;

	if (u->len == ESP_UUID_LEN_16) {
		out[0] = (unsigned char)(u->uuid.uuid16 >> 8);
		out[1] = (unsigned char)u->uuid.uuid16;
		return 2;
	}
	if (u->len == ESP_UUID_LEN_128) {
		for (i = 0; i < 16; i++)
			out[i] = u->uuid.uuid128[15 - i];
		return 16;
	}
	return 0;
}

static void uuid_from(esp_bt_uuid_t *out, uint16_t len, const uint8_t *p)
{
	memset(out, 0, sizeof(*out));
	out->len = len;
	if (len == ESP_UUID_LEN_16)
		out->uuid.uuid16 = (uint16_t)(p[0] | p[1] << 8);
	else if (len == ESP_UUID_LEN_32)
		out->uuid.uuid32 = (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
	else if (len == ESP_UUID_LEN_128)
		memcpy(out->uuid.uuid128, p, 16);
}

static int is_uuid16(const esp_bt_uuid_t *u, uint16_t v)
{
	return u->len == ESP_UUID_LEN_16 && u->uuid.uuid16 == v;
}

/* ---- connections ---- */

static struct conn *conn_of(const struct bts_peer *peer, int make)
{
	esp_bd_addr_t a;
	int i;

	bda_from(a, peer->address);
	for (i = 0; i < MAX_CONNS; i++)
		if (conns[i].used && !memcmp(conns[i].bda, a, 6))
			return &conns[i];
	if (!make)
		return NULL;
	for (i = 0; i < MAX_CONNS; i++)
		if (!conns[i].used) {
			conns[i].used = 1;
			conns[i].id = next_conn++;
			conns[i].random = peer->random;
			memcpy(conns[i].bda, a, 6);
			return &conns[i];
		}
	return NULL;
}

/* ---- the controller and the host ---- */

esp_err_t esp_bt_controller_mem_release(esp_bt_mode_t mode)
{
	(void)mode;
	return ESP_OK;
}

esp_err_t esp_bt_controller_init(esp_bt_controller_config_t *cfg)
{
	(void)cfg;
	controller = 1;
	return ESP_OK;
}

esp_err_t esp_bt_controller_enable(esp_bt_mode_t mode)
{
	(void)mode;
	controller = 2;
	return ESP_OK;
}

esp_err_t esp_bt_controller_disable(void)
{
	controller = 1;
	return ESP_OK;
}

esp_err_t esp_bt_controller_deinit(void)
{
	controller = 0;
	return ESP_OK;
}

esp_bt_controller_status_t esp_bt_controller_get_status(void)
{
	return (esp_bt_controller_status_t)controller;
}

esp_err_t esp_bluedroid_init(void)
{
	inited = 1;
	return ESP_OK;
}

esp_err_t esp_bluedroid_init_with_cfg(esp_bluedroid_config_t *cfg)
{
	(void)cfg;
	inited = 1;
	return ESP_OK;
}

esp_bluedroid_status_t esp_bluedroid_get_status(void)
{
	return enabled ? ESP_BLUEDROID_STATUS_ENABLED : inited ? ESP_BLUEDROID_STATUS_INITIALIZED : ESP_BLUEDROID_STATUS_UNINITIALIZED;
}

static void on_link(struct bts *b, const struct bts_peer *peer, int up, void *user);
static const struct bts_events events = { .link = on_link };

esp_err_t esp_bluedroid_enable(void)
{
	struct bts_config config = { .events = &events };
	char name[33];

	if (!inited)
		return ESP_ERR_INVALID_STATE;
	if (bts)
		return ESP_OK;
	btshare_esp_name(name);
	config.name = name;
	config.adapter = getenv("BTSHARE_ADAPTER");
	bts = bts_join(&config);
	if (!bts) {
		fprintf(stderr, "bluedroid on btshare: %s\n", bts_why());
		return ESP_FAIL;
	}
	enabled = 1;
	return ESP_OK;
}

esp_err_t esp_bluedroid_disable(void)
{
	unsigned i;

	if (bts)
		bts_leave(bts);	/* takes its items with it */
	bts = NULL;
	enabled = 0;
	adv.item = scan.item = pairing = NULL;
	for (i = 0; i < MAX_SVCS; i++)
		svcs[i].item = NULL;
	return ESP_OK;
}

esp_err_t esp_bluedroid_deinit(void)
{
	inited = 0;
	return ESP_OK;
}

const uint8_t *esp_bt_dev_get_address(void)
{
	static esp_bd_addr_t own;

	if (!bts)
		return NULL;
	bda_from(own, bts_adapter(bts));
	return own;
}

/* ---- GAP: advertising ---- */

esp_err_t esp_ble_gap_register_callback(esp_gap_ble_cb_t callback)
{
	gap_cb = callback;
	return ESP_OK;
}

esp_err_t esp_ble_gap_set_device_name(const char *name)
{
	snprintf(device_name, sizeof(device_name), "%s", name);
	return ESP_OK;
}

static int put(uint8_t *buf, unsigned *len, uint8_t type, const void *value, unsigned n)
{
	if (*len + 2 + n > 31)
		return -1;
	buf[(*len)++] = (uint8_t)(n + 1);
	buf[(*len)++] = type;
	memcpy(buf + *len, value, n);
	*len += n;
	return 0;
}

esp_err_t esp_ble_gap_config_adv_data(esp_ble_adv_data_t *d)
{
	static const uint8_t base[12] = { 0xfb, 0x34, 0x9b, 0x5f, 0x80, 0x00, 0x00, 0x80, 0x00, 0x10, 0x00, 0x00 };
	uint8_t *buf = d->set_scan_rsp ? adv.rsp : adv.data;
	unsigned *len = d->set_scan_rsp ? &adv.rsp_len : &adv.data_len;
	uint8_t tmp[31];
	unsigned i, n16 = 0;
	int rc = 0;

	*len = 0;
	if (!d->set_scan_rsp)
		adv.discoverable = (d->flag & (ESP_BLE_ADV_FLAG_GEN_DISC | ESP_BLE_ADV_FLAG_LIMIT_DISC)) != 0;
	/* services first, the name last: as Bluedroid, the name is what is cut when there is no room */
	for (i = 0; i + 16 <= d->service_uuid_len && d->p_service_uuid; i += 16) {
		const uint8_t *u = d->p_service_uuid + i;

		if (!memcmp(u, base, 12) && !u[14] && !u[15] && n16 < 14) {	/* a 16-bit one, written out */
			tmp[n16 * 2] = u[12];
			tmp[n16 * 2 + 1] = u[13];
			n16++;
		} else {
			rc |= put(buf, len, 0x07, u, 16);
		}
	}
	if (n16)
		rc |= put(buf, len, 0x03, tmp, n16 * 2);
	if (d->include_txpower) {
		tmp[0] = 0;
		rc |= put(buf, len, 0x0a, tmp, 1);
	}
	if (d->appearance) {
		tmp[0] = (uint8_t)d->appearance, tmp[1] = (uint8_t)(d->appearance >> 8);
		rc |= put(buf, len, 0x19, tmp, 2);
	}
	if (d->manufacturer_len && d->p_manufacturer_data)
		rc |= put(buf, len, 0xff, d->p_manufacturer_data, d->manufacturer_len);
	if (d->service_data_len && d->p_service_data)
		rc |= put(buf, len, 0x16, d->p_service_data, d->service_data_len);
	if (d->include_name) {
		unsigned room = 31 - *len - (d->set_scan_rsp || !adv.discoverable ? 0 : 3), n = (unsigned)strlen(device_name);

		if (room >= 3)
			put(buf, len, n + 2 <= room ? 0x09 : 0x08, device_name, n + 2 <= room ? n : room - 2);
	}
	if (d->set_scan_rsp)
		gap_event(ESP_GAP_BLE_SCAN_RSP_DATA_SET_COMPLETE_EVT)->scan_rsp_data_cmpl.status =
			rc ? ESP_BT_STATUS_FAIL : ESP_BT_STATUS_SUCCESS;
	else
		gap_event(ESP_GAP_BLE_ADV_DATA_SET_COMPLETE_EVT)->adv_data_cmpl.status = rc ? ESP_BT_STATUS_FAIL : ESP_BT_STATUS_SUCCESS;
	return ESP_OK;
}

/* Data that the program made itself: without its flags field, which btshare adds. */
static int raw_to(uint8_t *buf, unsigned *len, const uint8_t *data, unsigned n, int *discoverable)
{
	unsigned at = 0;

	*len = 0;
	while (at + 1 < n && data[at]) {
		unsigned l = data[at];

		if (at + 1 + l > n)
			return -1;
		if (data[at + 1] == 0x01) {
			if (discoverable && l >= 2)
				*discoverable = (data[at + 2] & 0x03) != 0;
		} else {
			if (*len + 1 + l > 31)
				return -1;
			memcpy(buf + *len, data + at, l + 1);
			*len += l + 1;
		}
		at += 1 + l;
	}
	return 0;
}

esp_err_t esp_ble_gap_config_adv_data_raw(uint8_t *raw, uint32_t len)
{
	int rc = raw_to(adv.data, &adv.data_len, raw, len, &adv.discoverable);

	gap_event(ESP_GAP_BLE_ADV_DATA_RAW_SET_COMPLETE_EVT)->adv_data_raw_cmpl.status = rc ? ESP_BT_STATUS_FAIL : ESP_BT_STATUS_SUCCESS;
	return ESP_OK;
}

esp_err_t esp_ble_gap_config_scan_rsp_data_raw(uint8_t *raw, uint32_t len)
{
	int rc = raw_to(adv.rsp, &adv.rsp_len, raw, len, NULL);

	gap_event(ESP_GAP_BLE_SCAN_RSP_DATA_RAW_SET_COMPLETE_EVT)->scan_rsp_data_raw_cmpl.status =
		rc ? ESP_BT_STATUS_FAIL : ESP_BT_STATUS_SUCCESS;
	return ESP_OK;
}

esp_err_t esp_ble_gap_start_advertising(esp_ble_adv_params_t *p)
{
	struct bts_spec spec = { .kind = BTS_ADVERT };

	if (!bts)
		return ESP_ERR_INVALID_STATE;
	if (adv.item)
		bts_remove(adv.item);
	spec.advert.data = adv.data;
	spec.advert.data_len = adv.data_len;
	spec.advert.scan_rsp = adv.rsp_len ? adv.rsp : NULL;
	spec.advert.scan_rsp_len = adv.rsp_len;
	spec.advert.connectable = p->adv_type == ADV_TYPE_IND;
	spec.advert.discoverable = adv.discoverable && adv.data_len <= 28;
	spec.advert.min_ms = p->adv_int_min * 5u / 8;	/* in units of 0.625 ms */
	spec.advert.max_ms = p->adv_int_max * 5u / 8;
	adv.item = bts_add(bts, &spec);
	if (!adv.item)
		fprintf(stderr, "bluedroid on btshare: not advertising: %s\n", bts_why());
	gap_event(ESP_GAP_BLE_ADV_START_COMPLETE_EVT)->adv_start_cmpl.status = adv.item ? ESP_BT_STATUS_SUCCESS : ESP_BT_STATUS_FAIL;
	return ESP_OK;
}

esp_err_t esp_ble_gap_stop_advertising(void)
{
	if (adv.item)
		bts_remove(adv.item);
	adv.item = NULL;
	gap_event(ESP_GAP_BLE_ADV_STOP_COMPLETE_EVT)->adv_stop_cmpl.status = ESP_BT_STATUS_SUCCESS;
	return ESP_OK;
}

/*
 * A private address of the program's own is not set: the adapter has its address, which is every
 * program's. The program is told that it is done, so that it goes on.
 */
esp_err_t esp_ble_gap_config_local_privacy(bool privacy_enable)
{
	(void)privacy_enable;
	gap_event(ESP_GAP_BLE_SET_LOCAL_PRIVACY_COMPLETE_EVT)->local_privacy_cmpl.status = ESP_BT_STATUS_SUCCESS;
	return ESP_OK;
}

/* The link's timing is the adapter's and the other device's to settle: the program is told its wish came true. */
esp_err_t esp_ble_gap_update_conn_params(esp_ble_conn_update_params_t *p)
{
	esp_ble_gap_cb_param_t *ev = gap_event(ESP_GAP_BLE_UPDATE_CONN_PARAMS_EVT);

	ev->update_conn_params.status = ESP_BT_STATUS_SUCCESS;
	memcpy(ev->update_conn_params.bda, p->bda, 6);
	ev->update_conn_params.min_int = p->min_int;
	ev->update_conn_params.max_int = p->max_int;
	ev->update_conn_params.latency = p->latency;
	ev->update_conn_params.conn_int = p->max_int;
	ev->update_conn_params.timeout = p->timeout;
	return ESP_OK;
}

/* ---- GAP: scanning ---- */

uint8_t *esp_ble_resolve_adv_data(uint8_t *data, uint8_t type, uint8_t *length)
{
	unsigned at = 0;

	*length = 0;
	while (data && at + 1 < 62 && data[at]) {
		if (data[at + 1] == type) {
			*length = (uint8_t)(data[at] - 1);
			return data + at + 2;
		}
		at += 1u + data[at];
	}
	return NULL;
}

static void found(struct bts_item *item, const struct bts_found *dev, void *user)
{
	esp_ble_gap_cb_param_t *ev = gap_event(ESP_GAP_BLE_SCAN_RESULT_EVT);
	unsigned n = dev->data_len > 62 ? 62 : dev->data_len;

	(void)item;
	(void)user;
	ev->scan_rst.search_evt = ESP_GAP_SEARCH_INQ_RES_EVT;
	bda_from(ev->scan_rst.bda, dev->address);
	ev->scan_rst.dev_type = ESP_BT_DEVICE_TYPE_BLE;
	ev->scan_rst.ble_addr_type = dev->random ? BLE_ADDR_TYPE_RANDOM : BLE_ADDR_TYPE_PUBLIC;
	ev->scan_rst.ble_evt_type = dev->connectable ? ESP_BLE_EVT_CONN_ADV : ESP_BLE_EVT_NON_CONN_ADV;
	ev->scan_rst.rssi = dev->rssi;
	memcpy(ev->scan_rst.ble_adv, dev->data, n);
	ev->scan_rst.adv_data_len = (uint8_t)n;
}

esp_err_t esp_ble_gap_set_scan_params(esp_ble_scan_params_t *p)
{
	scan.params = *p;
	gap_event(ESP_GAP_BLE_SCAN_PARAM_SET_COMPLETE_EVT)->scan_param_cmpl.status = ESP_BT_STATUS_SUCCESS;
	return ESP_OK;
}

esp_err_t esp_ble_gap_start_scanning(uint32_t duration)
{
	struct bts_spec spec = { .kind = BTS_SCAN };

	if (!bts)
		return ESP_ERR_INVALID_STATE;
	if (scan.item)
		bts_remove(scan.item);
	spec.scan.active = scan.params.scan_type == BLE_SCAN_TYPE_ACTIVE;
	spec.scan.repeat_ms = scan.params.scan_duplicate == BLE_SCAN_DUPLICATE_DISABLE ? 1000 : 0;
	spec.scan.found = found;
	scan.item = bts_add(bts, &spec);
	scan.until = duration ? btshare_esp_now() + (long long)duration * 1000 : 0;
	gap_event(ESP_GAP_BLE_SCAN_START_COMPLETE_EVT)->scan_start_cmpl.status = scan.item ? ESP_BT_STATUS_SUCCESS : ESP_BT_STATUS_FAIL;
	return ESP_OK;
}

esp_err_t esp_ble_gap_stop_scanning(void)
{
	if (scan.item)
		bts_remove(scan.item);
	scan.item = NULL;
	gap_event(ESP_GAP_BLE_SCAN_STOP_COMPLETE_EVT)->scan_stop_cmpl.status = ESP_BT_STATUS_SUCCESS;
	return ESP_OK;
}

/* ---- GAP: pairing ---- */

static void on_paired(struct bts_item *item, const struct bts_peer *peer, int ok, void *user)
{
	esp_ble_gap_cb_param_t *ev = gap_event(ESP_GAP_BLE_AUTH_CMPL_EVT);

	(void)item;
	(void)user;
	bda_from(ev->ble_security.auth_cmpl.bd_addr, peer->address);
	ev->ble_security.auth_cmpl.success = ok ? true : false;
	ev->ble_security.auth_cmpl.addr_type = peer->random ? BLE_ADDR_TYPE_RANDOM : BLE_ADDR_TYPE_PUBLIC;
	ev->ble_security.auth_cmpl.dev_type = ESP_BT_DEVICE_TYPE_BLE;
	ev->ble_security.auth_cmpl.auth_mode = ESP_LE_AUTH_BOND;
}

/* Devices can pair once the program has asked for bonding, or a characteristic wants encryption. */
static void open_pairing(void)
{
	struct bts_spec spec = { .kind = BTS_PAIRING };

	if (!bts || pairing)
		return;
	spec.pairing.paired = on_paired;
	pairing = bts_add(bts, &spec);
	if (!pairing)
		fprintf(stderr, "bluedroid on btshare: devices cannot pair now: %s\n", bts_why());
}

esp_err_t esp_ble_gap_set_security_param(esp_ble_sm_param_t param_type, void *value, uint8_t len)
{
	if (param_type == ESP_BLE_SM_AUTHEN_REQ_MODE && len >= 1 && (*(uint8_t *)value & ESP_LE_AUTH_BOND))
		wants_bonding = 1;
	return ESP_OK;
}

/* A device pairs when it wants to; pairing is "just works", so there is nothing to confirm. */
esp_err_t esp_ble_gap_security_rsp(esp_bd_addr_t bd_addr, bool accept)
{
	(void)bd_addr;
	(void)accept;
	return ESP_OK;
}

esp_err_t esp_ble_set_encryption(esp_bd_addr_t bd_addr, esp_ble_sec_act_t sec_act)
{
	(void)bd_addr;
	(void)sec_act;
	return ESP_ERR_NOT_SUPPORTED;
}

esp_err_t esp_ble_remove_bond_device(esp_bd_addr_t bd_addr)
{
	char address[18];

	bda_str(address, bd_addr);
	return bts && bts_forget(bts, address) == 0 ? ESP_OK : ESP_FAIL;
}

/* Pairing is "just works": no passkey or number is asked for, so there is none to answer. */
esp_err_t esp_ble_passkey_reply(esp_bd_addr_t bd_addr, bool accept, uint32_t passkey)
{
	(void)bd_addr;
	(void)accept;
	(void)passkey;
	return ESP_ERR_NOT_SUPPORTED;
}

esp_err_t esp_ble_confirm_reply(esp_bd_addr_t bd_addr, bool accept)
{
	(void)bd_addr;
	(void)accept;
	return ESP_ERR_NOT_SUPPORTED;
}

esp_err_t esp_ble_oob_req_reply(esp_bd_addr_t bd_addr, uint8_t *TK, uint8_t len)
{
	(void)bd_addr;
	(void)TK;
	(void)len;
	return ESP_ERR_NOT_SUPPORTED;
}

/* The bonds are btshare's, and are the adapter's and not this program's: the program is shown none. */
int esp_ble_get_bond_device_num(void)
{
	return 0;
}

esp_err_t esp_ble_get_bond_device_list(int *dev_num, esp_ble_bond_dev_t *dev_list)
{
	(void)dev_list;
	if (dev_num)
		*dev_num = 0;
	return ESP_OK;
}

/* btshare does not end a link: other programs may be using it. */
esp_err_t esp_ble_gap_disconnect(esp_bd_addr_t remote_device)
{
	(void)remote_device;
	return ESP_ERR_NOT_SUPPORTED;
}

/* ---- GATT server: the table ---- */

esp_err_t esp_ble_gatts_register_callback(esp_gatts_cb_t callback)
{
	gatts_cb = callback;
	return ESP_OK;
}

esp_err_t esp_ble_gatt_set_local_mtu(uint16_t mtu)
{
	(void)mtu;	/* the kernel settles the size with the other device */
	return ESP_OK;
}

esp_err_t esp_ble_gatts_app_register(uint16_t app_id)
{
	esp_ble_gatts_cb_param_t *ev;
	int i;

	for (i = 0; i < MAX_APPS && apps[i].used; i++)
		;
	ev = gatts_event(ESP_GATTS_REG_EVT, (esp_gatt_if_t)(i < MAX_APPS ? i + 1 : ESP_GATT_IF_NONE));
	ev->reg.app_id = app_id;
	ev->reg.status = i < MAX_APPS ? ESP_GATT_OK : ESP_GATT_NO_RESOURCES;
	if (i < MAX_APPS) {
		apps[i].used = 1;
		apps[i].app_id = app_id;
	}
	return ESP_OK;
}

static struct attr *attr_by_handle(uint16_t handle)
{
	unsigned i;

	for (i = 0; i < n_attrs; i++)
		if (attrs[i].handle == handle)
			return &attrs[i];
	return NULL;
}

/* A service has a run of handles, as in Bluedroid: each of its attributes takes the next one. */
static struct attr *new_attr(enum attr_kind kind, int svc, int chr, const esp_bt_uuid_t *uuid)
{
	struct attr *a;

	if (n_attrs == MAX_ATTRS || svcs[svc].next >= svcs[svc].end)
		return NULL;
	a = &attrs[n_attrs++];
	memset(a, 0, sizeof(*a));
	a->kind = kind;
	a->handle = svcs[svc].next++;
	a->svc = svc;
	a->chr = chr;
	if (uuid)
		a->uuid = *uuid;
	return a;
}

static int set_value(struct attr *a, const uint8_t *value, uint16_t len, uint16_t max)
{
	if (max < len)
		max = len;
	if (max > 512)
		return -1;
	if (max > a->max) {
		uint8_t *v = realloc(a->value, max);

		if (!v)
			return -1;
		a->value = v;
		a->max = max;
	}
	if (len > a->max)
		return -1;
	if (len)
		memcpy(a->value, value, len);
	a->len = len;
	return 0;
}

static int new_svc(esp_gatt_if_t gatts_if, const esp_bt_uuid_t *uuid, uint16_t num_handle)
{
	int i;

	for (i = 0; i < MAX_SVCS && svcs[i].used; i++)
		;
	if (i == MAX_SVCS)
		return -1;
	memset(&svcs[i], 0, sizeof(svcs[i]));
	svcs[i].used = 1;
	svcs[i].gatts_if = gatts_if;
	svcs[i].uuid = *uuid;
	svcs[i].next = next_handle;
	svcs[i].end = next_handle = (uint16_t)(next_handle + (num_handle ? num_handle : 1));
	return i;
}

static int svc_by_handle(uint16_t service_handle)
{
	struct attr *a = attr_by_handle(service_handle);

	return a && a->kind == A_SERVICE ? a->svc : -1;
}

esp_err_t esp_ble_gatts_create_service(esp_gatt_if_t gatts_if, esp_gatt_srvc_id_t *service_id, uint16_t num_handle)
{
	esp_ble_gatts_cb_param_t *ev = gatts_event(ESP_GATTS_CREATE_EVT, gatts_if);
	int s = new_svc(gatts_if, &service_id->id.uuid, num_handle);
	struct attr *a = s < 0 ? NULL : new_attr(A_SERVICE, s, -1, &service_id->id.uuid);

	ev->create.service_id = *service_id;
	ev->create.status = a ? ESP_GATT_OK : ESP_GATT_NO_RESOURCES;
	ev->create.service_handle = a ? a->handle : 0;
	return ESP_OK;
}

static struct attr *add_value(int s, const esp_bt_uuid_t *uuid, uint16_t perm, uint8_t props)
{
	struct svc *v = &svcs[s];
	struct attr *decl, *a;

	if (v->n == MAX_CHRS)
		return NULL;
	decl = new_attr(A_DECL, s, (int)v->n, NULL);
	a = new_attr(A_VALUE, s, (int)v->n, uuid);
	if (!decl || !a)
		return NULL;
	a->perm = perm;
	a->props = props;
	v->value_attr[v->n++] = (uint16_t)(a - attrs);
	v->dirty = 1;
	return a;
}

esp_err_t esp_ble_gatts_add_char(uint16_t service_handle, esp_bt_uuid_t *char_uuid, esp_gatt_perm_t perm,
				 esp_gatt_char_prop_t property, esp_attr_value_t *char_val, esp_attr_control_t *control)
{
	int s = svc_by_handle(service_handle);
	struct attr *a = s < 0 ? NULL : add_value(s, char_uuid, perm, property);
	esp_ble_gatts_cb_param_t *ev;

	if (s < 0)
		return ESP_ERR_INVALID_ARG;
	if (a) {
		a->auto_rsp = control && control->auto_rsp == ESP_GATT_AUTO_RSP;
		if (char_val)
			set_value(a, char_val->attr_value, char_val->attr_len, char_val->attr_max_len);
	}
	ev = gatts_event(ESP_GATTS_ADD_CHAR_EVT, svcs[s].gatts_if);
	ev->add_char.status = a ? ESP_GATT_OK : ESP_GATT_NO_RESOURCES;
	ev->add_char.attr_handle = a ? a->handle : 0;
	ev->add_char.service_handle = service_handle;
	ev->add_char.char_uuid = *char_uuid;
	return ESP_OK;
}

/*
 * A descriptor is kept for the program, which reads and sets it by its handle. Other devices see
 * only the one they subscribe with, which btshare serves; a write to it is given to the program.
 */
esp_err_t esp_ble_gatts_add_char_descr(uint16_t service_handle, esp_bt_uuid_t *descr_uuid, esp_gatt_perm_t perm,
				       esp_attr_value_t *descr_val, esp_attr_control_t *control)
{
	int s = svc_by_handle(service_handle);
	struct attr *a;
	esp_ble_gatts_cb_param_t *ev;

	if (s < 0 || !svcs[s].n)
		return ESP_ERR_INVALID_ARG;
	a = new_attr(A_DESCR, s, (int)svcs[s].n - 1, descr_uuid);
	if (a) {
		a->perm = perm;
		a->auto_rsp = control && control->auto_rsp == ESP_GATT_AUTO_RSP;
		if (descr_val)
			set_value(a, descr_val->attr_value, descr_val->attr_len, descr_val->attr_max_len);
	}
	ev = gatts_event(ESP_GATTS_ADD_CHAR_DESCR_EVT, svcs[s].gatts_if);
	ev->add_char_descr.status = a ? ESP_GATT_OK : ESP_GATT_NO_RESOURCES;
	ev->add_char_descr.attr_handle = a ? a->handle : 0;
	ev->add_char_descr.service_handle = service_handle;
	ev->add_char_descr.descr_uuid = *descr_uuid;
	return ESP_OK;
}

esp_err_t esp_ble_gatts_start_service(uint16_t service_handle)
{
	int s = svc_by_handle(service_handle);
	esp_ble_gatts_cb_param_t *ev;

	if (s < 0)
		return ESP_ERR_INVALID_ARG;
	svcs[s].started = 1;
	svcs[s].dirty = 1;
	ev = gatts_event(ESP_GATTS_START_EVT, svcs[s].gatts_if);
	ev->start.status = ESP_GATT_OK;
	ev->start.service_handle = service_handle;
	return ESP_OK;
}

esp_err_t esp_ble_gatts_stop_service(uint16_t service_handle)
{
	int s = svc_by_handle(service_handle);
	esp_ble_gatts_cb_param_t *ev;

	if (s < 0)
		return ESP_ERR_INVALID_ARG;
	svcs[s].started = 0;
	svcs[s].dirty = 1;
	ev = gatts_event(ESP_GATTS_STOP_EVT, svcs[s].gatts_if);
	ev->stop.status = ESP_GATT_OK;
	ev->stop.service_handle = service_handle;
	return ESP_OK;
}

/* A whole service as one table: the declarations are rows of it, and each row gets a handle. */
esp_err_t esp_ble_gatts_create_attr_tab(const esp_gatts_attr_db_t *db, esp_gatt_if_t gatts_if, uint16_t max_nb_attr,
					uint8_t srvc_inst_id)
{
	esp_ble_gatts_cb_param_t *ev = gatts_event(ESP_GATTS_CREAT_ATTR_TAB_EVT, gatts_if);
	uint16_t *handles = calloc(max_nb_attr ? max_nb_attr : 1, sizeof(*handles));
	uint8_t props = 0;
	int s = -1, ok = handles != NULL;
	unsigned i;

	ev->add_attr_tab.svc_inst_id = srvc_inst_id;
	ev->add_attr_tab.num_handle = max_nb_attr;
	ev->add_attr_tab.handles = handles;
	for (i = 0; ok && i < max_nb_attr; i++) {
		const esp_attr_desc_t *d = &db[i].att_desc;
		esp_bt_uuid_t uuid, type;
		struct attr *a = NULL;

		uuid_from(&type, d->uuid_length, d->uuid_p);
		if (is_uuid16(&type, ESP_GATT_UUID_PRI_SERVICE) || is_uuid16(&type, ESP_GATT_UUID_SEC_SERVICE)) {
			if (s >= 0 || !d->value) {
				ok = 0;
				break;
			}
			uuid_from(&uuid, d->length, d->value);
			s = new_svc(gatts_if, &uuid, max_nb_attr);
			a = s < 0 ? NULL : new_attr(A_SERVICE, s, -1, &uuid);
			if (a)
				ev->add_attr_tab.svc_uuid = uuid;
		} else if (s < 0) {
			ok = 0;
			break;
		} else if (is_uuid16(&type, ESP_GATT_UUID_CHAR_DECLARE)) {
			props = d->value ? d->value[0] : 0;	/* the row after it is the value, added with it */
			continue;
		} else if (is_uuid16(&type, ESP_GATT_UUID_INCLUDE_SERVICE)) {
			svcs[s].next++;	/* services are not included in others: the row keeps its handle */
			continue;
		} else if (i && is_uuid16(&(esp_bt_uuid_t){ .len = db[i - 1].att_desc.uuid_length,
							    .uuid.uuid16 = db[i - 1].att_desc.uuid_length == 2 ?
							    (uint16_t)(db[i - 1].att_desc.uuid_p[0] | db[i - 1].att_desc.uuid_p[1] << 8) : 0 },
					  ESP_GATT_UUID_CHAR_DECLARE)) {
			a = add_value(s, &type, d->perm, props);
			if (a)
				handles[i - 1] = (uint16_t)(a->handle - 1);	/* the declaration's row */
		} else if (svcs[s].n) {
			a = new_attr(A_DESCR, s, (int)svcs[s].n - 1, &type);
			if (a)
				a->perm = d->perm;
		}
		if (!a) {
			ok = 0;
			break;
		}
		handles[i] = a->handle;
		if (a->kind != A_SERVICE) {
			a->auto_rsp = db[i].attr_control.auto_rsp == ESP_GATT_AUTO_RSP;
			set_value(a, d->value, d->value ? d->length : 0, d->max_length);
		}
	}
	ev->add_attr_tab.status = ok && s >= 0 ? ESP_GATT_OK : ESP_GATT_ERROR;
	return ESP_OK;
}

esp_gatt_status_t esp_ble_gatts_get_attr_value(uint16_t attr_handle, uint16_t *length, const uint8_t **value)
{
	struct attr *a = attr_by_handle(attr_handle);

	*length = a ? a->len : 0;
	*value = a ? a->value : NULL;
	return a ? ESP_GATT_OK : ESP_GATT_INVALID_HANDLE;
}

esp_err_t esp_ble_gatts_set_attr_value(uint16_t attr_handle, uint16_t length, const uint8_t *value)
{
	struct attr *a = attr_by_handle(attr_handle);
	esp_ble_gatts_cb_param_t *ev;

	if (!a)
		return ESP_ERR_INVALID_ARG;
	ev = gatts_event(ESP_GATTS_SET_ATTR_VAL_EVT, svcs[a->svc].gatts_if);
	ev->set_attr_val.attr_handle = attr_handle;
	ev->set_attr_val.srvc_handle = 0;
	ev->set_attr_val.status = set_value(a, value, length, 0) == 0 ? ESP_GATT_OK : ESP_GATT_INVALID_ATTR_LEN;
	return ESP_OK;
}

/* ---- GATT server: what devices do ---- */

static int svc_of(struct bts_item *item)
{
	int i;

	for (i = 0; i < MAX_SVCS; i++)
		if (svcs[i].used && svcs[i].item == item)
			return i;
	return -1;
}

/* Give a read or a write to the program, now: its answer has to be there when this returns. */
static void ask(int event, esp_gatt_if_t gatts_if, esp_ble_gatts_cb_param_t *param, uint32_t trans_id)
{
	rsp.waiting = 1;
	rsp.answered = 0;
	rsp.trans_id = trans_id;
	if (gatts_cb)
		gatts_cb((esp_gatts_cb_event_t)event, gatts_if, param);
	rsp.waiting = 0;
}

esp_err_t esp_ble_gatts_send_response(esp_gatt_if_t gatts_if, uint16_t conn_id, uint32_t trans_id, esp_gatt_status_t status,
				      esp_gatt_rsp_t *r)
{
	(void)gatts_if;
	(void)conn_id;
	if (!rsp.waiting || trans_id != rsp.trans_id)
		return ESP_OK;	/* too late: the device has its answer. See the README. */
	rsp.answered = 1;
	rsp.status = status;
	rsp.len = 0;
	if (r && r->attr_value.len <= sizeof(rsp.value)) {
		rsp.len = r->attr_value.len;
		memcpy(rsp.value, r->attr_value.value, rsp.len);
	}
	return ESP_OK;
}

static int on_read(struct bts_item *item, unsigned chr, const struct bts_peer *peer, unsigned char *out, void *user)
{
	int s = svc_of(item);
	struct conn *c = conn_of(peer, 1);
	esp_ble_gatts_cb_param_t param;
	struct attr *a;

	(void)user;
	if (s < 0 || chr >= svcs[s].n || !c)
		return -1;
	a = &attrs[svcs[s].value_attr[chr]];
	memset(&param, 0, sizeof(param));
	param.read.conn_id = c->id;
	param.read.trans_id = next_trans++;
	memcpy(param.read.bda, c->bda, 6);
	param.read.handle = a->handle;
	param.read.need_rsp = !a->auto_rsp;
	ask(ESP_GATTS_READ_EVT, svcs[s].gatts_if, &param, param.read.trans_id);
	if (a->auto_rsp) {
		memcpy(out, a->value, a->len);
		return a->len;
	}
	if (!rsp.answered || rsp.status != ESP_GATT_OK)
		return -1;
	memcpy(out, rsp.value, rsp.len);
	return rsp.len;
}

static int write_to(struct attr *a, struct conn *c, const unsigned char *data, unsigned len)
{
	esp_ble_gatts_cb_param_t param;
	uint8_t copy[512];

	if (len > sizeof(copy))
		return -1;
	if (a->auto_rsp && set_value(a, data, (uint16_t)len, 0) != 0)
		return -1;
	memcpy(copy, data, len);
	memset(&param, 0, sizeof(param));
	param.write.conn_id = c->id;
	param.write.trans_id = next_trans++;
	memcpy(param.write.bda, c->bda, 6);
	param.write.handle = a->handle;
	param.write.need_rsp = !a->auto_rsp;
	param.write.len = (uint16_t)len;
	param.write.value = copy;
	ask(ESP_GATTS_WRITE_EVT, svcs[a->svc].gatts_if, &param, param.write.trans_id);
	return !rsp.answered || rsp.status == ESP_GATT_OK ? 0 : -1;
}

static int on_write(struct bts_item *item, unsigned chr, const struct bts_peer *peer, const unsigned char *data, unsigned len,
		    void *user)
{
	int s = svc_of(item);
	struct conn *c = conn_of(peer, 1);

	(void)user;
	if (s < 0 || chr >= svcs[s].n || !c)
		return -1;
	return write_to(&attrs[svcs[s].value_attr[chr]], c, data, len);
}

/* A device subscribes by writing the characteristic's configuration descriptor: the program sees that write. */
static void on_subscribed(struct bts_item *item, unsigned chr, const struct bts_peer *peer, int on, void *user)
{
	int s = svc_of(item);
	struct conn *c = conn_of(peer, 1);
	unsigned char value[2] = { 0, 0 };
	unsigned i;

	(void)user;
	if (s < 0 || chr >= svcs[s].n || !c)
		return;
	if (on)
		value[0] = attrs[svcs[s].value_attr[chr]].props & ESP_GATT_CHAR_PROP_BIT_NOTIFY ? 1 : 2;
	for (i = 0; i < n_attrs; i++)
		if (attrs[i].kind == A_DESCR && attrs[i].svc == s && attrs[i].chr == (int)chr &&
		    is_uuid16(&attrs[i].uuid, ESP_GATT_UUID_CHAR_CLIENT_CONFIG)) {
			write_to(&attrs[i], c, value, 2);
			return;
		}
}

/* A new value goes to every device that subscribed: btshare does not send to one device alone. */
esp_err_t esp_ble_gatts_send_indicate(esp_gatt_if_t gatts_if, uint16_t conn_id, uint16_t attr_handle, uint16_t value_len,
				      uint8_t *value, bool need_confirm)
{
	struct attr *a = attr_by_handle(attr_handle);
	esp_ble_gatts_cb_param_t *ev;
	int rc;

	(void)need_confirm;
	if (!a || a->kind != A_VALUE || !svcs[a->svc].item)
		return ESP_ERR_INVALID_ARG;
	rc = bts_notify(svcs[a->svc].item, (unsigned)a->chr, value, value_len);
	ev = gatts_event(ESP_GATTS_CONF_EVT, gatts_if);
	ev->conf.status = rc == 0 ? ESP_GATT_OK : ESP_GATT_ERROR;
	ev->conf.conn_id = conn_id;
	ev->conf.handle = attr_handle;
	return ESP_OK;
}

/* Bring btshare's services in line with the program's table, once the program has stopped changing it. */
static void sync_services(void)
{
	int s;
	unsigned k;

	for (s = 0; s < MAX_SVCS; s++) {
		struct svc *v = &svcs[s];
		struct bts_spec spec = { .kind = BTS_GATT_SERVICE };

		if (!v->used || !v->dirty || !bts)
			continue;
		v->dirty = 0;
		if (v->item)
			bts_remove(v->item);
		v->item = NULL;
		if (!v->started || !v->n)
			continue;
		spec.gatt.uuid_len = uuid_written(v->w_uuid, &v->uuid);
		spec.gatt.uuid = v->w_uuid;
		for (k = 0; k < v->n; k++) {
			struct attr *a = &attrs[v->value_attr[k]];

			v->chrcs[k].uuid_len = uuid_written(v->w_chr[k], &a->uuid);
			v->chrcs[k].uuid = v->w_chr[k];
			v->chrcs[k].properties = a->props & (BTS_CHRC_READ | BTS_CHRC_WRITE_NO_ANSWER | BTS_CHRC_WRITE | BTS_CHRC_NOTIFY);
			if (a->props & ESP_GATT_CHAR_PROP_BIT_INDICATE)
				v->chrcs[k].properties |= BTS_CHRC_NOTIFY;
			v->chrcs[k].encrypted = (a->perm & (ESP_GATT_PERM_READ_ENCRYPTED | ESP_GATT_PERM_READ_ENC_MITM |
							    ESP_GATT_PERM_WRITE_ENCRYPTED | ESP_GATT_PERM_WRITE_ENC_MITM)) != 0;
			if (v->chrcs[k].encrypted)
				wants_bonding = 1;
		}
		spec.gatt.chrcs = v->chrcs;
		spec.gatt.n_chrcs = v->n;
		spec.gatt.read = on_read;
		spec.gatt.write = on_write;
		spec.gatt.subscribed = on_subscribed;
		v->item = bts_add(bts, &spec);
		if (!v->item)
			fprintf(stderr, "bluedroid on btshare: a service was not added: %s\n", bts_why());
	}
	if (wants_bonding)
		open_pairing();
}

/* ---- links ---- */

static void on_link(struct bts *b, const struct bts_peer *peer, int up, void *user)
{
	struct conn *c;
	int i;

	(void)b;
	(void)user;
	if (up) {
		if (!adv.item || conn_of(peer, 0))
			return;	/* not through this program's advertisement */
		c = conn_of(peer, 1);
		if (!c)
			return;
		/* as on an ESP32, the advertising ends with the connection: the program starts it again */
		bts_remove(adv.item);
		adv.item = NULL;
	} else {
		c = conn_of(peer, 0);
		if (!c)
			return;
		c->used = 0;
	}
	for (i = 0; i < MAX_APPS; i++) {
		esp_ble_gatts_cb_param_t *ev;

		if (!apps[i].used)
			continue;
		ev = gatts_event(up ? ESP_GATTS_CONNECT_EVT : ESP_GATTS_DISCONNECT_EVT, (esp_gatt_if_t)(i + 1));
		if (up) {
			ev->connect.conn_id = c->id;
			ev->connect.link_role = 1;
			memcpy(ev->connect.remote_bda, c->bda, 6);
			ev->connect.ble_addr_type = c->random ? BLE_ADDR_TYPE_RANDOM : BLE_ADDR_TYPE_PUBLIC;
		} else {
			ev->disconnect.conn_id = c->id;
			memcpy(ev->disconnect.remote_bda, c->bda, 6);
			ev->disconnect.reason = ESP_GATT_CONN_TERMINATE_PEER_USER;
		}
	}
}

/* ---- the loop ---- */

/* One turn: the waiting events, the table, and what the adapter has to say within WAIT_MS. */
static int turn(int wait_ms)
{
	struct pollfd p = { .events = POLLIN };

	deliver();
	sync_services();
	if (!bts) {
		if (wait_ms > 0)
			poll(NULL, 0, wait_ms);
		return 0;
	}
	if (scan.item && scan.until && btshare_esp_now() >= scan.until) {
		bts_remove(scan.item);
		scan.item = NULL;
		gap_event(ESP_GAP_BLE_SCAN_RESULT_EVT)->scan_rst.search_evt = ESP_GAP_SEARCH_INQ_CMPL_EVT;
	}
	p.fd = bts_fd(bts);
	poll(&p, 1, q_len ? 0 : wait_ms);
	return bts_dispatch(bts);
}

/* A program that waits in app_main() lets the layer work meanwhile. */
void vTaskDelay(TickType_t ticks)
{
	long long until = btshare_esp_now() + (long long)ticks;
	long long left;

	while ((left = until - btshare_esp_now()) > 0)
		turn(left > 200 ? 200 : (int)left);
}

void app_main(void);

__attribute__((weak)) int main(void)
{
	setvbuf(stdout, NULL, _IOLBF, 0);
	app_main();
	while (bts || q_len)
		if (turn(200) != 0) {
			fprintf(stderr, "bluedroid on btshare: the adapter's management socket failed\n");
			break;
		}
	return 0;
}
