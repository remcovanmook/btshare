# btshare: a library, a small tool, and tests that need no Bluetooth.
CC      ?= cc
AR      ?= ar
CFLAGS  ?= -Os -g
WARN     = -std=gnu11 -Wall -Wextra -Wshadow -Wformat=2 -Werror
PREFIX     ?= /usr/local
LIBEXECDIR ?= $(PREFIX)/libexec
# The group whose members may use Bluetooth without being root: it may run the helper.
GROUP      ?= bluetooth
ALL      = $(WARN) $(CFLAGS) -Iinclude -DBTS_HELPER='"$(LIBEXECDIR)/btshare-helper"'

SRC = src/claim.c src/mgmt.c src/addr.c src/keys.c src/join.c src/item.c src/advert.c src/scan.c src/channel.c src/pairing.c src/sdp.c src/gatt.c src/helper.c
OBJ = $(SRC:src/%.c=obj/%.o)

all: libbtshare.a btshare btshare-helper

obj/%.o: src/%.c src/internal.h include/btshare.h
	@mkdir -p obj
	$(CC) $(ALL) -c -o $@ $<

libbtshare.a: $(OBJ)
	$(AR) rcs $@ $(OBJ)

btshare: tools/btshare.c libbtshare.a
	$(CC) $(ALL) $(LDFLAGS) -o $@ tools/btshare.c libbtshare.a

btshare-helper: tools/helper.c libbtshare.a
	$(CC) $(ALL) $(LDFLAGS) -o $@ tools/helper.c libbtshare.a

obj/test_%: tests/test_%.c libbtshare.a
	$(CC) $(ALL) $(LDFLAGS) -o $@ $< libbtshare.a

check: obj/test_claim obj/test_keys obj/test_advert obj/test_scan
	obj/test_claim
	obj/test_keys
	obj/test_advert
	obj/test_scan

install: all
	install -d $(DESTDIR)$(PREFIX)/lib $(DESTDIR)$(PREFIX)/include $(DESTDIR)$(PREFIX)/bin $(DESTDIR)$(LIBEXECDIR)
	install -m 644 libbtshare.a $(DESTDIR)$(PREFIX)/lib/
	install -m 644 include/btshare.h $(DESTDIR)$(PREFIX)/include/
	install -m 755 btshare $(DESTDIR)$(PREFIX)/bin/
	install -m 4750 -o root -g $(GROUP) btshare-helper $(DESTDIR)$(LIBEXECDIR)/

clean:
	rm -rf obj libbtshare.a btshare btshare-helper

.PHONY: all check install clean
