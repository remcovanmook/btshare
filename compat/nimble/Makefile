# SPDX-License-Identifier: BSD-2-Clause
# The NimBLE layer: libbtshare-nimble.a, and ESP-IDF's bleprph example built on it unchanged.
BTSHARE	?= ../..
N	:= ../upstream/esp-nimble
I	:= ../upstream/esp-idf
CC	?= cc
CFLAGS	?= -Os -g
WARN	:= -Wall -Wextra -Werror

# NimBLE's headers (as system headers: their warnings are not ours), with ESP-IDF's settings and
# buffers; include/ has what stands in for the rest of ESP-IDF, and comes first.
INC := -Iinclude -I../esp/include -I$(BTSHARE)/include \
	-isystem $(N)/nimble/include -isystem $(N)/nimble/host/include -isystem $(N)/nimble/host/util/include \
	-isystem $(N)/nimble/host/services/gap/include -isystem $(N)/nimble/host/services/gatt/include \
	-isystem $(N)/nimble/host/services/ans/include -isystem $(N)/nimble/host/store/config/include \
	-isystem $(N)/nimble/transport/include -isystem $(N)/porting/nimble/include -isystem $(N)/porting/npl/linux/include \
	-isystem $(I)/components/bt/porting/include \
	-isystem $(I)/components/bt/host/nimble/port/include \
	-include ../esp/include/esp_err.h -include include/sdkconfig.h
EX := $(I)/examples/bluetooth/nimble

all: libbtshare-nimble.a

$(N)/nimble $(I)/components:
	../fetch.sh

obj/%.o: src/%.c | $(N)/nimble $(I)/components
	@mkdir -p obj
	$(CC) -std=gnu11 $(CFLAGS) $(WARN) -D_GNU_SOURCE $(INC) -c $< -o $@

libbtshare-nimble.a: obj/host.o obj/mbuf.o
	$(AR) rcs $@ $^

# The check: Espressif's peripheral example, its sources as they are. Only its serial console,
# which is FreeRTOS and a UART, is left out (obj/example_console.o stands in).
# The example's own settings, as its menuconfig has them. Add -DCONFIG_EXAMPLE_ENCRYPTION=1 for a
# characteristic that asks for an encrypted link.
EXAMPLE_FLAGS ?= -DCONFIG_EXAMPLE_IO_TYPE=3 -DCONFIG_EXAMPLE_BONDING=1
EXAMPLE := $(EX)/bleprph/main/main.c $(EX)/bleprph/main/gatt_svr.c $(EX)/common/nimble_peripheral_utils/misc.c
bleprph: libbtshare-nimble.a tests/console.c $(BTSHARE)/libbtshare.a
	$(CC) -std=gnu11 $(CFLAGS) -w $(INC) -I$(EX)/common/nimble_peripheral_utils -I$(EX)/bleprph/main \
		$(EXAMPLE_FLAGS) \
		$(EXAMPLE) tests/console.c libbtshare-nimble.a $(BTSHARE)/libbtshare.a -o $@

check: bleprph

clean:
	rm -rf obj libbtshare-nimble.a bleprph

.PHONY: all check clean
