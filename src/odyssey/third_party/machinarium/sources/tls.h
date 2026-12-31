#ifndef MM_TLS_H
#define MM_TLS_H

/*
 * machinarium.
 *
 * cooperative multitasking engine.
 */

/* YB includes */
#include <stdbool.h>

void mm_tls_engine_init(void);
void mm_tls_engine_free(void);

static inline int mm_tls_is_active(mm_io_t *io)
{
	return io->tls_ssl != NULL;
}

void mm_tls_init(mm_io_t *);
void mm_tls_free(mm_io_t *);
void mm_tls_error_reset(mm_io_t *);
int mm_tls_handshake(mm_io_t *, uint32_t);
int mm_tls_write(mm_io_t *, char *, int);
int mm_tls_writev(mm_io_t *, struct iovec *, int);
int mm_tls_read_pending(mm_io_t *);
int mm_tls_read(mm_io_t *, char *, int);
int mm_tls_verify_common_name(mm_io_t *, char *);
int yb_mm_tls_get_peer_cert_der(mm_io_t *, unsigned char **buf, int *len);
int yb_mm_tls_get_server_cert_hash(mm_io_t *, unsigned char *buf, int *len);
SSL_CTX *mm_tls_get_context(mm_io_t *io, int is_client);

/* YB: Defined in be-secure-openssl.c when built under YB_CONN_MGR. */
extern int be_tls_init(bool isServerStart);
extern SSL_CTX *yb_be_tls_take_context(void);

/* YB: Defined in yb_pg_tls_link_support.c. */
extern pthread_mutex_t yb_pg_tls_link_support_lock;
void yb_mm_tls_bind_pg_ssl_globals(mm_tls_t *tls);
void yb_pg_tls_set_current_io(mm_io_t *io);
void yb_pg_tls_report_error(const char *fmt, ...)
	__attribute__((format(printf, 1, 2)));

#endif /* MM_TLS_H */
