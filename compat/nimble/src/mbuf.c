// SPDX-License-Identifier: BSD-2-Clause
/*
 * NimBLE's buffers, as far as a program meets them: a value that is read or written comes in an
 * os_mbuf. NimBLE chains small buffers from pools; here an mbuf is one piece of memory, which is
 * enough for values (512 bytes at most) and needs no pools.
 */
#include <stdlib.h>
#include <string.h>

#include "host/ble_hs.h"
#include "os/os_mbuf.h"

#define CAPACITY	1024

struct os_mbuf *os_msys_get_pkthdr(uint16_t dsize, uint16_t user_hdr_len)
{
	uint16_t hdr = (uint16_t)(sizeof(struct os_mbuf_pkthdr) + user_hdr_len);
	struct os_mbuf *om = calloc(1, sizeof(*om) + hdr + CAPACITY);

	(void)dsize;
	if (!om)
		return NULL;
	om->om_pkthdr_len = (uint8_t)hdr;
	om->om_data = om->om_databuf + hdr;
	return om;
}

int os_mbuf_free_chain(struct os_mbuf *om)
{
	free(om);
	return 0;
}

static uint8_t *end_of(struct os_mbuf *om)
{
	return om->om_databuf + om->om_pkthdr_len + CAPACITY;
}

void *os_mbuf_extend(struct os_mbuf *om, uint16_t len)
{
	uint8_t *at = om->om_data + om->om_len;

	if (at + len > end_of(om))
		return NULL;
	om->om_len = (uint16_t)(om->om_len + len);
	OS_MBUF_PKTHDR(om)->omp_len = om->om_len;
	return at;
}

int os_mbuf_append(struct os_mbuf *om, const void *data, uint16_t len)
{
	void *at = os_mbuf_extend(om, len);

	if (!at)
		return OS_ENOMEM;
	memcpy(at, data, len);
	return 0;
}

int os_mbuf_copydata(const struct os_mbuf *om, int off, int len, void *dst)
{
	if (off < 0 || len < 0 || off + len > om->om_len)
		return -1;
	memcpy(dst, om->om_data + off, (size_t)len);
	return 0;
}

struct os_mbuf *ble_hs_mbuf_att_pkt(void)
{
	return os_msys_get_pkthdr(0, 0);
}

struct os_mbuf *ble_hs_mbuf_from_flat(const void *buf, uint16_t len)
{
	struct os_mbuf *om = os_msys_get_pkthdr(0, 0);

	if (om && os_mbuf_append(om, buf, len) != 0) {
		free(om);
		return NULL;
	}
	return om;
}

int ble_hs_mbuf_to_flat(const struct os_mbuf *om, void *flat, uint16_t max_len, uint16_t *out_copy_len)
{
	if (om->om_len > max_len)
		return BLE_HS_EMSGSIZE;
	memcpy(flat, om->om_data, om->om_len);
	if (out_copy_len)
		*out_copy_len = om->om_len;
	return 0;
}
