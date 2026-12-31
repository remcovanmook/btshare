# btshare: a library, a small tool, and tests that need no Bluetooth.
CC      ?= cc
AR      ?= ar
CFLAGS  ?= -Os -g
WARN     = -std=gnu11 -Wall -Wextra -Wshadow -Wformat=2 -Werror
PREFIX     ?= /usr/local
LIBEXECDIR ?= $(PREFIX)/libexec
# The group whose members may use Bluetooth without being root: it may run the helper.
GROUP      ?= bluetooth
PYTHON     ?= python3
ALL      = $(WARN) $(CFLAGS) -Iinclude -DBTS_HELPER='"$(LIBEXECDIR)/btshare-helper"'

SRC = src/claim.c src/mgmt.c src/addr.c src/keys.c src/join.c src/item.c src/advert.c src/scan.c src/channel.c src/pairing.c src/sdp.c src/gatt.c src/gattc.c src/helper.c
OBJ = $(SRC:src/%.c=obj/%.o)

SO  = libbtshare.so.0
PIC = $(SRC:src/%.c=obj/pic/%.o)

all: libbtshare.a $(SO) btshare btshare-helper btshare.pc

obj/%.o: src/%.c src/internal.h include/btshare.h
	@mkdir -p obj
	$(CC) $(ALL) -c -o $@ $<

libbtshare.a: $(OBJ)
	$(AR) rcs $@ $(OBJ)

# The shared library, for programs and languages that load it at run time. Only the calls in
# btshare.h are visible from outside (BTS_API). The number in its name is BTS_ABI.
obj/pic/%.o: src/%.c src/internal.h include/btshare.h
	@mkdir -p obj/pic
	$(CC) $(ALL) -fPIC -fvisibility=hidden -c -o $@ $<

$(SO): $(PIC)
	$(CC) $(ALL) -shared -Wl,-soname,$(SO) $(LDFLAGS) -o $@ $(PIC)
	ln -sf $(SO) libbtshare.so

btshare.pc: btshare.pc.in Makefile
	sed 's|@PREFIX@|$(PREFIX)|' btshare.pc.in > $@

btshare: tools/btshare.c libbtshare.a
	$(CC) $(ALL) $(LDFLAGS) -o $@ tools/btshare.c libbtshare.a

btshare-helper: tools/helper.c libbtshare.a
	$(CC) $(ALL) $(LDFLAGS) -o $@ tools/helper.c libbtshare.a

obj/test_%: tests/test_%.c libbtshare.a
	$(CC) $(ALL) $(LDFLAGS) -o $@ $< libbtshare.a

check: obj/test_claim obj/test_dirs obj/test_use obj/test_keys obj/test_given obj/test_advert obj/test_scan
	obj/test_claim
	obj/test_dirs
	obj/test_use
	obj/test_keys
	obj/test_given
	obj/test_advert
	obj/test_scan

# Fuzzing: each target (tests/fuzz_*.c) gives made-up bytes to the code that takes bytes from a
# device, or from a file, with the sanitizers watching. Needs clang. Every target runs for
# FUZZ_SECONDS, starting from the examples in tests/corpus. What it finds goes to obj/corpus, its
# log to obj/fuzz_NAME.log, and the input of a failure to obj/crash-*. A target is built from the
# sources themselves, not from the library, so that all of it is watched.
FUZZ_TARGETS  = sdp gatt gattc scan keys
FUZZ_CC      ?= clang
FUZZ_SECONDS ?= 30
obj/fuzz_%: tests/fuzz_%.c tests/fuzz.h $(SRC) src/internal.h include/btshare.h
	@mkdir -p obj
	$(FUZZ_CC) $(WARN) -O1 -g -fsanitize=fuzzer,address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer \
		-Iinclude -DBTS_HELPER='"$(LIBEXECDIR)/btshare-helper"' -o $@ $< $(filter-out src/$*.c,$(SRC))

# One rule for each target, so that "make -j5 fuzz" runs them at the same time: each has its own
# log and its own directory, and uses one processor.
fuzz: $(FUZZ_TARGETS:%=fuzz-%)

fuzz-%: obj/fuzz_%
	@mkdir -p obj/corpus/$*
	@if obj/fuzz_$* -max_total_time=$(FUZZ_SECONDS) -use_value_profile=1 -max_len=2048 -artifact_prefix=obj/ \
		obj/corpus/$* tests/corpus/$* >obj/fuzz_$*.log 2>&1; then \
		echo "ok: fuzz $*: `grep -o 'Done [0-9]* runs' obj/fuzz_$*.log`"; \
	else \
		tail -60 obj/fuzz_$*.log; echo "FAIL: fuzz $*"; exit 1; \
	fi

# The library as a small program takes it: without the kinds of item it leaves out. Two sets: what
# btclient uses (join, scan, pairing, connections), and the least there is (join and connections).
SMALL_1 = claim mgmt addr keys join item scan channel pairing helper
SMALL_2 = claim mgmt addr keys join item channel pairing helper
check-small:
	@mkdir -p obj/small1 obj/small2
	@for f in $(SMALL_1); do $(CC) $(ALL) -DBTS_NO_ADVERT -DBTS_NO_LISTEN -DBTS_NO_GATT -DBTS_NO_GATT_CLIENT -c -o obj/small1/$$f.o src/$$f.c || exit 1; done
	$(CC) $(ALL) $(LDFLAGS) -o obj/small1/small tests/small.c obj/small1/*.o
	@for f in $(SMALL_2); do $(CC) $(ALL) -DBTS_NO_ADVERT -DBTS_NO_SCAN -DBTS_NO_LISTEN -DBTS_NO_GATT -DBTS_NO_GATT_CLIENT -c -o obj/small2/$$f.o src/$$f.c || exit 1; done
	$(CC) $(ALL) $(LDFLAGS) -o obj/small2/small tests/small.c obj/small2/*.o
	@echo "ok: the library builds and links with kinds left out"

# The bindings for other languages describe btshare.h's structures in their own way: obj/abi prints
# the layout that C has, and their tests compare with it.
obj/abi: tests/abi.c include/btshare.h
	@mkdir -p obj
	$(CC) $(ALL) -o $@ tests/abi.c

# Python: the module loads the shared library. No Bluetooth needed.
check-python: $(SO) obj/abi
	BTSHARE_LIB=$(CURDIR)/$(SO) BTSHARE_ABI_TOOL=$(CURDIR)/obj/abi PYTHONPATH=bindings/python \
		$(PYTHON) -m unittest discover -s bindings/python/tests -v

# Lua: a module that holds the library.
check-lua:
	$(MAKE) -C bindings/lua check

# Go, Rust and Node: each compiles the library in.
check-go:
	cd bindings/go && go vet ./... && go test .

check-rust: obj/abi
	cd bindings/rust && BTSHARE_ABI_TOOL=$(CURDIR)/obj/abi cargo test

check-node:
	$(MAKE) -C bindings/node check

# MicroPython: its Unix port, fetched and built with the module in it.
check-micropython: libbtshare.a
	$(MAKE) -C bindings/micropython check

# Programs written for other Bluetooth stacks, built on the library: each layer's check builds one
# of that stack's own examples, unchanged. They fetch the stack's headers.
check-nimble: libbtshare.a
	$(MAKE) -C compat/nimble check

check-bluedroid: libbtshare.a
	$(MAKE) -C compat/bluedroid check

install: all
	install -d $(DESTDIR)$(PREFIX)/lib $(DESTDIR)$(PREFIX)/include $(DESTDIR)$(PREFIX)/bin $(DESTDIR)$(LIBEXECDIR)
	install -m 644 libbtshare.a $(DESTDIR)$(PREFIX)/lib/
	install -m 755 $(SO) $(DESTDIR)$(PREFIX)/lib/
	ln -sf $(SO) $(DESTDIR)$(PREFIX)/lib/libbtshare.so
	install -d $(DESTDIR)$(PREFIX)/lib/pkgconfig
	install -m 644 btshare.pc $(DESTDIR)$(PREFIX)/lib/pkgconfig/
	install -m 644 include/btshare.h $(DESTDIR)$(PREFIX)/include/
	install -m 755 btshare $(DESTDIR)$(PREFIX)/bin/
	install -m 4750 -o root -g $(GROUP) btshare-helper $(DESTDIR)$(LIBEXECDIR)/

clean:
	rm -rf obj libbtshare.a libbtshare.so libbtshare.so.0 btshare.pc btshare btshare-helper

.PHONY: all check fuzz check-small check-python check-lua check-go check-rust check-node check-micropython check-nimble check-bluedroid \
	install clean
