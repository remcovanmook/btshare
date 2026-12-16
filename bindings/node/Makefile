# btshare for Node.js: the addon, btshare.node, which holds the library.
#
#   make            the addon, against Node's headers in NODE_INC
#   make check      tests that need no Bluetooth
CC       ?= cc
NODE     ?= node
NODE_INC ?= /usr/include/node
CFLAGS   ?= -Os -g
TOP       = ../..
HELPER   ?= /usr/local/libexec/btshare-helper
ALL       = -std=gnu11 -Wall -Wextra -Werror $(CFLAGS) -fPIC -I$(TOP)/include -I$(NODE_INC) -DNODE_GYP_MODULE_NAME=btshare

obj/%.o: $(TOP)/src/%.c $(wildcard $(TOP)/src/*.h) $(TOP)/include/btshare.h
	@mkdir -p obj
	$(CC) $(ALL) -fvisibility=hidden -DBTS_HELPER='"$(HELPER)"' -c -o $@ $<

LIB = $(patsubst $(TOP)/src/%.c,obj/%.o,$(wildcard $(TOP)/src/*.c))

btshare.node: btshare.c $(LIB)
	$(CC) $(ALL) -shared -o $@ btshare.c $(LIB)

check: btshare.node
	$(NODE) test.js

clean:
	rm -rf obj btshare.node

.PHONY: check clean
