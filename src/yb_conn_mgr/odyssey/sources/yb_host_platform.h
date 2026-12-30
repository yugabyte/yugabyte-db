#ifndef YB_HOST_PLATFORM_H
#define YB_HOST_PLATFORM_H

/*
 * Odyssey.
 *
 * Scalable PostgreSQL connection pooler.
 */

/*
 * YB: Services that the pooler asks of the product it is built into: the
 * credential for the server, and memory management.
 * The implementation is chosen at build time: the sources in the CMake variable
 * YB_OD_PLATFORM_SOURCES, or yb_host_platform.c when that is empty. It may be
 * C++ and is compiled outside this directory, so this file includes no pooler
 * headers.
 */

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Returns the password that the pooler logs in to the server with, or NULL when
 * the host provides none: the pooler then refuses to start, and a running one
 * ignores the config reload. An empty string counts as a password. The caller
 * releases the result with free().
 *
 * Called at startup and on each config reload. A changed password applies to
 * clients that connect after the reload. Clients that are already connected
 * keep the old one until they disconnect, also for new server connections
 * opened to run their queries, so the server has to accept both meanwhile.
 */
char *yb_host_server_password(void);

/*
 * Returns a printable profile of the live heap, or NULL when unavailable.
 * The caller releases it with free().
 */
char *yb_host_heap_profile(void);

/* Sets the average number of allocated bytes between two heap samples. */
void yb_host_set_heap_sample_period(uint64_t period_bytes);

/*
 * Returns free heap memory to the OS if the allocator holds enough of it to be
 * worthwhile. Returns true if any was released.
 */
bool yb_host_release_free_memory(void);

#ifdef __cplusplus
}
#endif

#endif /* YB_HOST_PLATFORM_H */
