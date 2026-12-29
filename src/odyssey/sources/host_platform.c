
/*
 * Odyssey.
 *
 * Scalable PostgreSQL connection pooler.
 */

/* YB: Used when the host product supplies no implementation. */

#include "sources/host_platform.h"

#include <stddef.h>

/* No default can be right for every host, so each one has to choose. */
char *od_host_server_password(void)
{
	return NULL;
}

char *od_host_heap_profile(void)
{
	return NULL;
}

void od_host_set_heap_sample_period(uint64_t period_bytes)
{
	(void)period_bytes;
}

bool od_host_release_free_memory(void)
{
	return false;
}
