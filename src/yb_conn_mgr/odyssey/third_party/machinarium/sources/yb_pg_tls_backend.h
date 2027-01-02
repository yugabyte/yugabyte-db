/*
 * YB: Stand-ins for the backend facilities that Postgres's be_tls_init() uses.
 *
 * Included only by be-secure-openssl.c under YB_CONN_MGR, after all Postgres
 * headers, so that the macros below change its code but not those headers.
 * What that file needs from other files of the backend at link time is in
 * yb_pg_tls_link_support.h.
 *
 * Nothing here is thread-safe: mm_tls_get_context() holds
 * yb_pg_tls_link_support_lock around be_tls_init().
 */

#ifndef YB_PG_TLS_BACKEND_H
#define YB_PG_TLS_BACKEND_H

#include <assert.h> /* for its Assert() */
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

/* Certificates per host name (ssl_sni, pg_hosts.conf) are not supported. */
#define ssl_sni false
#define load_hosts(hosts, err_msg) HOSTSFILE_DISABLED
#define HostsFileName "pg_hosts.conf"

/*
 * Memory contexts.  be_tls_init() allocates in one of its own, which it deletes
 * on failure and be_tls_destroy() deletes otherwise.  A callback registered
 * there frees the OpenSSL objects.
 *
 * The allocation functions have names of their own because the frontend
 * libpgcommon, which the pooler links, defines palloc0() and pstrdup() too.
 */
typedef struct yb_pg_tls_chunk {
	struct yb_pg_tls_chunk *next;
	max_align_t data[];
} yb_pg_tls_chunk_t;

typedef struct {
	yb_pg_tls_chunk_t *chunks;
	MemoryContextCallback *callbacks;
} yb_pg_tls_memory_t;

static yb_pg_tls_memory_t *yb_pg_tls_current_memory;

/* Like palloc(), never returns NULL: the callers do not check. */
static void *yb_pg_tls_calloc(size_t size)
{
	void *ptr = calloc(1, size);

	if (ptr == NULL)
		abort();
	return ptr;
}

static void *yb_pg_tls_palloc0(size_t size)
{
	yb_pg_tls_chunk_t *chunk =
		yb_pg_tls_calloc(offsetof(yb_pg_tls_chunk_t, data) + size);

	chunk->next = yb_pg_tls_current_memory->chunks;
	yb_pg_tls_current_memory->chunks = chunk;
	return chunk->data;
}

static char *yb_pg_tls_pstrdup(const char *in)
{
	size_t size = strlen(in) + 1;

	return memcpy(yb_pg_tls_palloc0(size), in, size);
}

static MemoryContext yb_pg_tls_memory_create(void)
{
	return (MemoryContext)yb_pg_tls_calloc(sizeof(yb_pg_tls_memory_t));
}

static MemoryContext yb_pg_tls_memory_switch_to(MemoryContext context)
{
	yb_pg_tls_memory_t *old = yb_pg_tls_current_memory;

	yb_pg_tls_current_memory = (yb_pg_tls_memory_t *)context;
	return (MemoryContext)old;
}

static void yb_pg_tls_memory_register_callback(MemoryContext context,
					       MemoryContextCallback *cb)
{
	yb_pg_tls_memory_t *memory = (yb_pg_tls_memory_t *)context;

	cb->next = memory->callbacks;
	memory->callbacks = cb;
}

static void yb_pg_tls_memory_delete(MemoryContext context)
{
	yb_pg_tls_memory_t *memory = (yb_pg_tls_memory_t *)context;
	yb_pg_tls_chunk_t *chunk, *next;

	/* The callbacks are allocated in the context, so run them first. */
	for (MemoryContextCallback *cb = memory->callbacks; cb; cb = cb->next)
		cb->func(cb->arg);
	for (chunk = memory->chunks; chunk; chunk = next) {
		next = chunk->next;
		free(chunk);
	}
	free(memory);
}

#undef AllocSetContextCreate
#define AllocSetContextCreate(...) yb_pg_tls_memory_create()
#define MemoryContextSwitchTo yb_pg_tls_memory_switch_to
#define MemoryContextRegisterResetCallback yb_pg_tls_memory_register_callback
#define MemoryContextDelete yb_pg_tls_memory_delete
#define palloc0 yb_pg_tls_palloc0
#define pstrdup yb_pg_tls_pstrdup

#endif /* YB_PG_TLS_BACKEND_H */
