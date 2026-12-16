# SPDX-License-Identifier: BSD-2-Clause
# The Bluedroid layer: libbtshare-bluedroid.a, and two of ESP-IDF's GATT server examples built on
# it unchanged.
BTSHARE	?= ../..
I	:= ../upstream/esp-idf
CC	?= cc
CFLAGS	?= -Os -g
WARN	:= -Wall -Wextra -Werror

# Bluedroid's API headers from ESP-IDF (as system headers: their warnings are not ours);
# include/ and ../esp/include have what stands in for the rest of ESP-IDF, and come first.
INC := -Iinclude -I../esp/include -I$(BTSHARE)/include \
	-isystem $(I)/components/bt/host/bluedroid/api/include/api \
	-include ../esp/include/esp_err.h -include include/sdkconfig.h
EX := $(I)/examples/bluetooth/bluedroid/ble

all: libbtshare-bluedroid.a

$(I)/components:
	../fetch.sh

obj/%.o: src/%.c | $(I)/components
	@mkdir -p obj
	$(CC) -std=gnu11 $(CFLAGS) $(WARN) -D_GNU_SOURCE $(INC) -c $< -o $@

libbtshare-bluedroid.a: obj/host.o
	$(AR) rcs $@ $^

# The checks: Espressif's GATT server examples, their sources as they are. One builds its
# services call by call, the other from a table.
gatt_server: libbtshare-bluedroid.a $(BTSHARE)/libbtshare.a
	$(CC) -std=gnu11 $(CFLAGS) -w $(INC) -DCONFIG_EXAMPLE_CHAR_READ_DATA_LEN=4 $(EX)/gatt_server/main/gatts_demo.c \
		libbtshare-bluedroid.a $(BTSHARE)/libbtshare.a -o $@

gatt_table: libbtshare-bluedroid.a $(BTSHARE)/libbtshare.a
	$(CC) -std=gnu11 $(CFLAGS) -w $(INC) -I$(EX)/gatt_server_service_table/main \
		$(EX)/gatt_server_service_table/main/gatts_table_creat_demo.c \
		libbtshare-bluedroid.a $(BTSHARE)/libbtshare.a -o $@

check: gatt_server gatt_table

clean:
	rm -rf obj libbtshare-bluedroid.a gatt_server gatt_table

.PHONY: all check clean
