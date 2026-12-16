# btshare: a library, a small tool, and tests that need no Bluetooth.
CC      ?= cc
AR      ?= ar
CFLAGS  ?= -Os -g
WARN     = -std=gnu11 -Wall -Wextra -Wshadow -Wformat=2 -Werror
ALL      = $(WARN) $(CFLAGS) -Iinclude

SRC = src/claim.c src/mgmt.c src/addr.c src/keys.c src/join.c
OBJ = $(SRC:src/%.c=obj/%.o)

all: libbtshare.a btshare

obj/%.o: src/%.c src/internal.h include/btshare.h
	@mkdir -p obj
	$(CC) $(ALL) -c -o $@ $<

libbtshare.a: $(OBJ)
	$(AR) rcs $@ $(OBJ)

btshare: tools/btshare.c libbtshare.a
	$(CC) $(ALL) $(LDFLAGS) -o $@ tools/btshare.c libbtshare.a

obj/test_%: tests/test_%.c libbtshare.a
	$(CC) $(ALL) $(LDFLAGS) -o $@ $< libbtshare.a

check: obj/test_claim obj/test_keys
	obj/test_claim
	obj/test_keys

clean:
	rm -rf obj libbtshare.a btshare

.PHONY: all check clean
