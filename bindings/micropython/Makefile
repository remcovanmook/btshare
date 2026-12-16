# SPDX-License-Identifier: BSD-2-Clause
# MicroPython with the btshare module: the Unix port, built from MicroPython's own source.
# MicroPython (MIT) is fetched at a fixed version into upstream/, which git ignores.
BTSHARE	?= ../..
MP_TAG	?= v1.29.0
MP	:= upstream/micropython
# the parts of the Unix port that need more of MicroPython's submodules are left out
MP_OPTS	:= MICROPY_PY_BTREE=0 MICROPY_PY_SSL=0 MICROPY_PY_FFI=0 MICROPY_PY_BLUETOOTH=0

all: micropython

$(MP)/py:
	mkdir -p upstream
	git clone -q --depth 1 -b $(MP_TAG) -c advice.detachedHead=false https://github.com/micropython/micropython $(MP)
	$(MAKE) -s -C $(MP)/ports/unix submodules $(MP_OPTS) > /dev/null

micropython: btshare/btshare_mp.c btshare/micropython.mk $(BTSHARE)/libbtshare.a | $(MP)/py
	$(MAKE) -s -C $(MP)/mpy-cross > /dev/null
	$(MAKE) -s -C $(MP)/ports/unix $(MP_OPTS) USER_C_MODULES=$(CURDIR) BTSHARE_TOP=$(abspath $(BTSHARE)) > /dev/null
	cp $(MP)/ports/unix/build-standard/micropython $@

check: micropython
	./micropython test.py

clean:
	rm -f micropython
	[ ! -d $(MP)/ports/unix ] || $(MAKE) -s -C $(MP)/ports/unix clean > /dev/null

.PHONY: all check clean
