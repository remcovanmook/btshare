// SPDX-License-Identifier: BSD-2-Clause
/*
 * The layout of the structures in btshare.h, one line for each: its name, its size, and the
 * offset of each field. The bindings for other languages describe the same structures in their
 * own way, and their tests compare with this, so that a change here cannot go unnoticed there.
 */
#include <stddef.h>
#include <stdio.h>

#include <btshare.h>

#define S(type)		printf("%s %zu", #type, sizeof(struct type))
#define F(type, field)	printf(" %s=%zu", #field, offsetof(struct type, field))
#define END		printf("\n")

int main(void)
{
	printf("abi %d\n", BTS_ABI);
	S(bts_gattc_chrc); F(bts_gattc_chrc, handle); F(bts_gattc_chrc, properties); F(bts_gattc_chrc, uuid); F(bts_gattc_chrc, uuid_len);
	F(bts_gattc_chrc, service); F(bts_gattc_chrc, service_len); F(bts_gattc_chrc, service_handle); END;
	S(bts_gattc_desc); F(bts_gattc_desc, handle); F(bts_gattc_desc, characteristic); F(bts_gattc_desc, uuid); F(bts_gattc_desc, uuid_len); END;
	S(bts_gatt_target); F(bts_gatt_target, address); F(bts_gatt_target, random); F(bts_gatt_target, security); F(bts_gatt_target, pair);
	F(bts_gatt_target, connected); F(bts_gatt_target, disconnected); F(bts_gatt_target, notified); F(bts_gatt_target, user); END;
	S(bts_events); F(bts_events, adapter); F(bts_events, link); END;
	S(bts_config); F(bts_config, name); F(bts_config, adapter); F(bts_config, events); F(bts_config, user);
	F(bts_config, run_dir); F(bts_config, key_dir); END;
	S(bts_advert); F(bts_advert, data); F(bts_advert, data_len); F(bts_advert, scan_rsp); F(bts_advert, scan_rsp_len);
	F(bts_advert, connectable); F(bts_advert, discoverable); F(bts_advert, min_ms); F(bts_advert, max_ms); END;
	S(bts_found); F(bts_found, address); F(bts_found, random); F(bts_found, rssi); F(bts_found, connectable);
	F(bts_found, data); F(bts_found, data_len); END;
	S(bts_scan); F(bts_scan, active); F(bts_scan, ad_type); F(bts_scan, value); F(bts_scan, value_len);
	F(bts_scan, repeat_ms); F(bts_scan, found); END;
	S(bts_peer); F(bts_peer, address); F(bts_peer, random); END;
	S(bts_listen); F(bts_listen, transport); F(bts_listen, number); F(bts_listen, security); F(bts_listen, accepted);
	F(bts_listen, service_uuid); F(bts_listen, service_uuid_len); F(bts_listen, service_name); END;
	S(bts_pairing); F(bts_pairing, seconds); F(bts_pairing, allow); F(bts_pairing, paired); F(bts_pairing, discoverable);
	F(bts_pairing, store); END;
	S(bts_chrc); F(bts_chrc, uuid); F(bts_chrc, uuid_len); F(bts_chrc, properties); F(bts_chrc, encrypted); END;
	S(bts_gatt); F(bts_gatt, uuid); F(bts_gatt, uuid_len); F(bts_gatt, chrcs); F(bts_gatt, n_chrcs);
	F(bts_gatt, read); F(bts_gatt, write); F(bts_gatt, subscribed); END;
	/* the union of the kinds, by its first member */
	S(bts_spec); F(bts_spec, kind); printf(" u=%zu", offsetof(struct bts_spec, advert)); F(bts_spec, notice); F(bts_spec, user); END;
	S(bts_target); F(bts_target, address); F(bts_target, random); F(bts_target, transport); F(bts_target, number);
	F(bts_target, security); F(bts_target, pair); F(bts_target, done); F(bts_target, user); END;
	return 0;
}
