
/*
 * YB: Host platform for the checks of the standalone build, see
 * yb_check_standalone_startup.sh. It gets a pooler past the check for a server
 * password. No server accepts this one.
 */

#include "sources/host_platform.h"

#include <stddef.h>
#include <string.h>

char *od_host_server_password(void)
{
	return strdup("dummy_password");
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
