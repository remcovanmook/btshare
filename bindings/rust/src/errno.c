// SPDX-License-Identifier: BSD-2-Clause
/* The error numbers that the crate gives itself: they are not the same on every kind of machine. */
#include <errno.h>

int btshare_rs_enotconn(void) { return ENOTCONN; }
int btshare_rs_etimedout(void) { return ETIMEDOUT; }
