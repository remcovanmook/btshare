# SPDX-License-Identifier: BSD-2-Clause
# The btshare module, for a build of MicroPython with USER_C_MODULES pointing at the directory above.
# The library itself is built first, in the top directory, and linked in.
BTSHARE_MOD_DIR := $(USERMOD_DIR)
BTSHARE_TOP ?= $(BTSHARE_MOD_DIR)/../../..

SRC_USERMOD += $(BTSHARE_MOD_DIR)/btshare_mp.c
CFLAGS_USERMOD += -I$(BTSHARE_TOP)/include
LDFLAGS_USERMOD += $(BTSHARE_TOP)/libbtshare.a
