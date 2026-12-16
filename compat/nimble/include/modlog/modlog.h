/* SPDX-License-Identifier: BSD-2-Clause */
/* NimBLE's logging, to the terminal: everything but the debug level. */
#ifndef H_MODLOG_
#define H_MODLOG_

#include <stdio.h>

#define MODLOG_MODULE_DFLT 255
#define MODLOG_DEBUG(mod, ...)		do { } while (0)
#define MODLOG_INFO(mod, ...)		do { printf(__VA_ARGS__); fflush(stdout); } while (0)
#define MODLOG_WARN(mod, ...)		MODLOG_INFO(mod, __VA_ARGS__)
#define MODLOG_ERROR(mod, ...)		MODLOG_INFO(mod, __VA_ARGS__)
#define MODLOG_CRITICAL(mod, ...)	MODLOG_INFO(mod, __VA_ARGS__)
#define MODLOG(level, mod, ...)		MODLOG_##level(mod, __VA_ARGS__)
#define MODLOG_DFLT(level, ...)		MODLOG(level, MODLOG_MODULE_DFLT, __VA_ARGS__)

#endif
