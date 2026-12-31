/*
 * YB: a config reload makes each worker drop its cached server SSL_CTXs without
 * breaking the sessions that still use them.
 */

#include <machinarium.h>
#include <machinarium_private.h>
#include <odyssey_test.h>

static int freed;

/* Runs for every SSL_CTX; ptr is set only on the ones the test marked. */
static void on_ctx_free(void *parent, void *ptr, CRYPTO_EX_DATA *ad, int idx,
			long argl, void *argp)
{
	(void)parent;
	(void)ad;
	(void)idx;
	(void)argl;
	(void)argp;
	if (ptr != NULL)
		++freed;
}

static mm_io_t *create_io(machine_tls_t *tls)
{
	mm_io_t *io = (mm_io_t *)machine_io_create();
	test(io != NULL);
	io->tls = (mm_tls_t *)tls;
	return io;
}

static machine_tls_t *create_tls(void)
{
	machine_tls_t *tls = machine_tls_create();
	test(tls != NULL);
	test(machine_tls_set_verify(tls, "none") == 0);
	return tls;
}

/*
 * YB: Steps:
 * 1. Build the SSL_CTX for a listener's TLS settings, check that the next
 *    lookup returns the cached one, and open a session on it.
 * 2. Reload: give the listener new TLS settings and invalidate the cache.
 * 3. Check that a lookup with the new settings builds a new SSL_CTX and
 *    caches it.
 * 4. Check that the reload dropped the old SSL_CTX from the cache but did not
 *    free it: it is freed only when its session is.
 */
static void test_reload(void *arg)
{
	(void)arg;
	int idx = SSL_CTX_get_ex_new_index(0, NULL, NULL, NULL, on_ctx_free);
	test(idx != -1);

	machine_tls_t *old_tls = create_tls();
	mm_io_t *old_io = create_io(old_tls);
	SSL_CTX *old_ctx = mm_tls_get_context(old_io, 0);
	test(old_ctx != NULL);
	test(SSL_CTX_set_ex_data(old_ctx, idx, &freed) == 1);
	test(mm_tls_get_context(old_io, 0) == old_ctx);

	SSL *session = SSL_new(old_ctx);
	test(session != NULL);

	/* What od_system_config_reload() does. */
	machine_tls_t *new_tls = create_tls();
	machine_tls_cache_invalidate();

	mm_io_t *new_io = create_io(new_tls);
	SSL_CTX *new_ctx = mm_tls_get_context(new_io, 0);
	test(new_ctx != NULL);
	test(new_ctx != old_ctx);
	test(mm_tls_get_context(new_io, 0) == new_ctx);

	/* The session holds the last reference to the old context. */
	test(freed == 0);
	SSL_free(session);
	test(freed == 1);

	/* machine_free() leaves the cache allocated, which LeakSanitizer reports. */
	mm_tls_ctx_t *cached = mm_self->server_tls_ctx;
	test(cached != NULL && cached->next == NULL);
	mm_self->server_tls_ctx = NULL;
	SSL_CTX_free(cached->tls_ctx);
	free(cached);

	machine_io_free((machine_io_t *)old_io);
	machine_io_free((machine_io_t *)new_io);
	machine_tls_free(old_tls);
	machine_tls_free(new_tls);
}

void machinarium_test_yb_tls_cache(void)
{
	/*
	 * be_tls_init() needs a certificate. Contexts are cached and purged the same
	 * way without it, and each test runs in its own process.
	 */
	test(setenv("YB_YSQL_CONN_MGR_FULL_TLS_HANDSHAKE", "false", 1) == 0);

	machinarium_init();

	int id;
	id = machine_create("test", test_reload, NULL);
	test(id != -1);

	int rc;
	rc = machine_wait(id);
	test(rc != -1);

	machinarium_free();
}
