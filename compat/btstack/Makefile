# SPDX-License-Identifier: BSD-2-Clause
# The BTstack layer: libbtshare-btstack.a, and BTstack's gatt_counter example built on it unchanged.
BTSHARE	?= ../..
B	:= ../upstream/btstack
CC	?= cc
PYTHON	?= python3
CFLAGS	?= -Os -g
WARN	:= -Wall -Wextra -Werror

# BTstack's headers (as system headers: their warnings are not ours); include/ has the
# configuration that every port of BTstack brings, and comes first.
INC := -Iinclude -I$(BTSHARE)/include -isystem $(B)/src -isystem $(B)/platform/posix

# What is BTstack's own and is built in as it is: its run loop, its utilities, and the code that
# reads its attribute database.
UPSTREAM := src/btstack_util.c src/btstack_linked_list.c src/btstack_run_loop.c src/ad_parser.c src/ble/att_db.c \
	platform/posix/btstack_run_loop_posix.c
UP_OBJ := $(patsubst %.c,obj/up/%.o,$(notdir $(UPSTREAM)))
vpath %.c $(B)/src $(B)/src/ble $(B)/platform/posix

all: libbtshare-btstack.a

$(B)/src:
	../fetch.sh

obj/host.o: src/host.c | $(B)/src
	@mkdir -p obj
	$(CC) -std=gnu11 $(CFLAGS) $(WARN) -D_GNU_SOURCE $(INC) -c $< -o $@

obj/up/%.o: %.c | $(B)/src
	@mkdir -p obj/up
	$(CC) -std=gnu11 $(CFLAGS) -w -D_GNU_SOURCE $(INC) -c $< -o $@

libbtshare-btstack.a: obj/host.o $(UP_OBJ)
	$(AR) rcs $@ $^

# The check: BTstack's GATT counter example, its source as it is. Its attribute database is made
# from its .gatt file by BTstack's own tool.
obj/gatt_counter.h: | $(B)/src
	@mkdir -p obj
	$(PYTHON) $(B)/tool/compile_gatt.py $(B)/example/gatt_counter.gatt $@ > /dev/null

gatt_counter: libbtshare-btstack.a obj/gatt_counter.h $(BTSHARE)/libbtshare.a
	$(CC) -std=gnu11 $(CFLAGS) -w $(INC) -Iobj $(B)/example/gatt_counter.c \
		libbtshare-btstack.a $(BTSHARE)/libbtshare.a -o $@

check: gatt_counter

clean:
	rm -rf obj libbtshare-btstack.a gatt_counter

.PHONY: all check clean
