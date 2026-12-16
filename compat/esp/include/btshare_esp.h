/* SPDX-License-Identifier: BSD-2-Clause */
/* What the layers for ESP-IDF's stacks share. */
#ifndef BTSHARE_ESP_H
#define BTSHARE_ESP_H

#include <ctype.h>
#include <stdlib.h>
#include <time.h>

/* The name the other programs on the adapter know this one by: BTSHARE_NAME, or the program's file. */
static inline void btshare_esp_name(char out[33])
{
	extern char *program_invocation_short_name;
	const char *from = getenv("BTSHARE_NAME");
	unsigned n = 0;

	if (!from || !*from)
		from = program_invocation_short_name;
	for (; *from && n < 32; from++)
		if (isalnum((unsigned char)*from) || *from == '_' || *from == '-')
			out[n++] = *from;
	if (!n)
		out[n++] = 'x';
	out[n] = 0;
}

static inline long long btshare_esp_now(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return (long long)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

#endif
