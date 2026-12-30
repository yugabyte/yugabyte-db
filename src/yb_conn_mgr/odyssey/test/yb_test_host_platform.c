
/*
 * YB: Host platform for the checks of the standalone build, see
 * yb_check_standalone_startup.sh. It gets a pooler past the check for a server
 * password. No server accepts this one.
 */

#include "sources/yb_host_platform.h"

#include <stddef.h>
#include <string.h>

char *yb_host_server_password(void)
{
	return strdup("dummy_password");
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
