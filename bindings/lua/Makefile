# btshare for Lua 5.4: a module, btshare.so, that holds the library.
#
#   make            the module, for the Lua that pkg-config finds as LUA_PC
#   make check      tests that need no Bluetooth
#
# To have it in an interpreter of your own instead: compile lbtshare.c and ../../src/*.c with it,
# and register luaopen_btshare under the name "btshare" (luaL_requiref, or package.preload).
CC      ?= cc
LUA     ?= lua5.4
LUA_PC  ?= lua5.4
CFLAGS  ?= -Os -g
TOP      = ../..
ALL      = -std=gnu11 -Wall -Wextra -Werror $(CFLAGS) -fPIC -fvisibility=hidden -I$(TOP)/include $(shell pkg-config --cflags $(LUA_PC))
HELPER  ?= /usr/local/libexec/btshare-helper

btshare.so: lbtshare.c $(wildcard $(TOP)/src/*.c $(TOP)/src/*.h) $(TOP)/include/btshare.h
	$(CC) $(ALL) -DBTS_HELPER='"$(HELPER)"' -DLUA_LIB -shared -o $@ lbtshare.c $(TOP)/src/*.c -Wl,--exclude-libs,ALL

check: btshare.so
	LUA_CPATH="./?.so" $(LUA) test.lua

clean:
	rm -f btshare.so

.PHONY: check clean
