/* SPDX-License-Identifier: BSD-2-Clause */
/* Between Go and the library: cgo cannot fill a union or make a C function pointer of a Go function. */
#ifndef BTSHARE_GO_GLUE_H
#define BTSHARE_GO_GLUE_H

#include <stdint.h>

#include <btshare.h>

struct bts *go_join(const char *name, const char *adapter, const char *run_dir, const char *key_dir, uintptr_t h);
struct bts_item *go_advertise(struct bts *b, const void *data, unsigned len, const void *rsp, unsigned rsp_len,
			      int connectable, int discoverable, unsigned min_ms, unsigned max_ms, uintptr_t h);
struct bts_item *go_scan(struct bts *b, int active, unsigned ad_type, const void *value, unsigned len, unsigned repeat_ms, uintptr_t h);
struct bts_item *go_listen(struct bts *b, int transport, unsigned number, int security, const void *uuid, unsigned uuid_len,
			   const char *name, uintptr_t h);
struct bts_item *go_pairing(struct bts *b, unsigned seconds, int ask, uintptr_t h);
struct bts_item *go_gatt(struct bts *b, const void *uuid, unsigned uuid_len, const struct bts_chrc *chrcs, unsigned n, uintptr_t h);
int go_connect(struct bts *b, const char *address, int random, int transport, unsigned number, int security, int pair, uintptr_t h);
int go_gatt_connect(struct bts *b, const char *address, int random, int security, int pair, uintptr_t h);
unsigned go_gattc_table(struct bts_gattc *g, struct bts_gattc_chrc **chrcs);
unsigned go_gattc_descriptors(struct bts_gattc *g, struct bts_gattc_desc **descs);
int go_gattc_read(struct bts_gattc *g, unsigned handle, uintptr_t h);
int go_gattc_write(struct bts_gattc *g, unsigned handle, const void *data, unsigned len, int with_answer, uintptr_t h);
int go_gattc_subscribe(struct bts_gattc *g, unsigned handle, int on, uintptr_t h);
/* errno as the library left it, and its words: cgo's own errno is only for the call it wraps */
int go_errno(void);
/* wait until FD is readable, for at most MS (-1: for ever): 1 when it is */
int go_wait(int fd, int ms);

#endif
