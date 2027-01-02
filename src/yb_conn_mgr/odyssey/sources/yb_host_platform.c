
/*
 * Odyssey.
 *
 * Scalable PostgreSQL connection pooler.
 */

/* YB: Used when the host product supplies no implementation. */

#include "sources/yb_host_platform.h"

#include <stddef.h>

/*
 * No default can be right for every host, so each one has to choose. NULL makes
 * the pooler refuse to start: a host supplies its own platform sources
 * (YB_OD_PLATFORM_SOURCES) that return a password its server accepts. A
 * password is the only credential this interface can supply today.
 */
char *yb_host_server_password(void)
{
	return NULL;
}

char *yb_host_heap_profile(void)
{
	return NULL;
}

void yb_host_set_heap_sample_period(uint64_t period_bytes)
{
	(void)period_bytes;
}

bool yb_host_release_free_memory(void)
{
	return false;
}
