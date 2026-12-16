
/*
 * machinarium.
 *
 * cooperative multitasking engine.
 */

#include <sys/poll.h>

#include <machinarium.h>
#include <machinarium_private.h>

MACHINE_API machine_tls_t *machine_tls_create(void)
{
	mm_errno_set(0);
	mm_tls_t *tls;
	tls = malloc(sizeof(*tls));
	if (tls == NULL) {
		mm_errno_set(ENOMEM);
		return NULL;
	}
	tls->verify = MM_TLS_NONE;
	tls->server = NULL;
	tls->protocols = NULL;
	tls->ca_path = NULL;
	tls->ca_file = NULL;
	tls->cert_file = NULL;
	tls->key_file = NULL;
	/* YB: Initialize to default values as in guc.c of Postgres */
	tls->yb_crl_file = NULL;
	tls->yb_crl_dir = NULL;
	tls->yb_cipher_list = NULL;
	tls->yb_prefer_server_ciphers = 1;
	tls->yb_ecdh_curve = NULL;
	tls->yb_dh_params_file = NULL;
	tls->yb_passphrase_command = NULL;
	tls->yb_max_protocol_version = NULL;
	return (machine_tls_t *)tls;
}

MACHINE_API void machine_tls_free(machine_tls_t *obj)
{
	mm_tls_t *tls = mm_cast(mm_tls_t *, obj);
	mm_errno_set(0);
	if (tls->protocols)
		free(tls->protocols);
	if (tls->server)
		free(tls->server);
	if (tls->ca_path)
		free(tls->ca_path);
	if (tls->ca_file)
		free(tls->ca_file);
	if (tls->cert_file)
		free(tls->cert_file);
	if (tls->key_file)
		free(tls->key_file);
	/* YB: Free up if set */
	if (tls->yb_crl_file)
		free(tls->yb_crl_file);
	if (tls->yb_crl_dir)
		free(tls->yb_crl_dir);
	if (tls->yb_cipher_list)
		free(tls->yb_cipher_list);
	if (tls->yb_ecdh_curve)
		free(tls->yb_ecdh_curve);
	if (tls->yb_dh_params_file)
		free(tls->yb_dh_params_file);
	if (tls->yb_passphrase_command)
		free(tls->yb_passphrase_command);
	if (tls->yb_max_protocol_version)
		free(tls->yb_max_protocol_version);
	free(tls);
}

MACHINE_API int machine_tls_set_verify(machine_tls_t *obj, char *mode)
{
	mm_tls_t *tls = mm_cast(mm_tls_t *, obj);
	if (strcasecmp(mode, "none") == 0)
		tls->verify = MM_TLS_NONE;
	else if (strcasecmp(mode, "peer") == 0)
		tls->verify = MM_TLS_PEER;
	else if (strcasecmp(mode, "peer_strict") == 0)
		tls->verify = MM_TLS_PEER_STRICT;
	else
		return -1;
	return 0;
}

MACHINE_API int machine_tls_set_server(machine_tls_t *obj, char *name)
{
	mm_tls_t *tls = mm_cast(mm_tls_t *, obj);
	mm_errno_set(0);
	char *string = strdup(name);
	if (string == NULL) {
		mm_errno_set(ENOMEM);
		return -1;
	}
	if (tls->server)
		free(tls->server);
	tls->server = string;
	return 0;
}

MACHINE_API int machine_tls_set_protocols(machine_tls_t *obj, char *protocols)
{
	mm_tls_t *tls = mm_cast(mm_tls_t *, obj);
	mm_errno_set(0);
	char *string = strdup(protocols);
	if (string == NULL) {
		mm_errno_set(ENOMEM);
		return -1;
	}
	if (tls->protocols)
		free(tls->protocols);
	tls->protocols = string;
	return 0;
}

MACHINE_API int
yb_machine_tls_set_max_protocol_version(machine_tls_t *obj, char *protocol)
{
	mm_tls_t *tls = mm_cast(mm_tls_t *, obj);
	mm_errno_set(0);
	char *string = strdup(protocol);
	if (string == NULL) {
		mm_errno_set(ENOMEM);
		return -1;
	}
	if (tls->yb_max_protocol_version)
		free(tls->yb_max_protocol_version);
	tls->yb_max_protocol_version = string;
	return 0;
}

MACHINE_API int machine_tls_set_ca_path(machine_tls_t *obj, char *path)
{
	mm_tls_t *tls = mm_cast(mm_tls_t *, obj);
	mm_errno_set(0);
	char *string = strdup(path);
	if (string == NULL) {
		mm_errno_set(ENOMEM);
		return -1;
	}
	if (tls->ca_path)
		free(tls->ca_path);
	tls->ca_path = string;
	return 0;
}

MACHINE_API int machine_tls_set_ca_file(machine_tls_t *obj, char *path)
{
	mm_tls_t *tls = mm_cast(mm_tls_t *, obj);
	mm_errno_set(0);
	char *string = strdup(path);
	if (string == NULL) {
		mm_errno_set(ENOMEM);
		return -1;
	}
	if (tls->ca_file)
		free(tls->ca_file);
	tls->ca_file = string;
	return 0;
}

MACHINE_API int machine_tls_set_cert_file(machine_tls_t *obj, char *path)
{
	mm_tls_t *tls = mm_cast(mm_tls_t *, obj);
	mm_errno_set(0);
	char *string = strdup(path);
	if (string == NULL) {
		mm_errno_set(ENOMEM);
		return -1;
	}
	if (tls->cert_file)
		free(tls->cert_file);
	tls->cert_file = string;
	return 0;
}

MACHINE_API int machine_tls_set_key_file(machine_tls_t *obj, char *path)
{
	mm_tls_t *tls = mm_cast(mm_tls_t *, obj);
	mm_errno_set(0);
	char *string = strdup(path);
	if (string == NULL) {
		mm_errno_set(ENOMEM);
		return -1;
	}
	if (tls->key_file)
		free(tls->key_file);
	tls->key_file = string;
	return 0;
}

MACHINE_API int yb_machine_tls_set_crl_file(machine_tls_t *obj, char *path)
{
	mm_tls_t *tls = mm_cast(mm_tls_t *, obj);
	mm_errno_set(0);
	char *string = strdup(path);
	if (string == NULL) {
		mm_errno_set(ENOMEM);
		return -1;
	}
	if (tls->yb_crl_file)
		free(tls->yb_crl_file);
	tls->yb_crl_file = string;
	return 0;
}

MACHINE_API int yb_machine_tls_set_crl_dir(machine_tls_t *obj, char *path)
{
	mm_tls_t *tls = mm_cast(mm_tls_t *, obj);
	mm_errno_set(0);
	char *string = strdup(path);
	if (string == NULL) {
		mm_errno_set(ENOMEM);
		return -1;
	}
	if (tls->yb_crl_dir)
		free(tls->yb_crl_dir);
	tls->yb_crl_dir = string;
	return 0;
}

MACHINE_API int yb_machine_tls_set_cipher_list(machine_tls_t *obj, char *ciphers)
{
	mm_tls_t *tls = mm_cast(mm_tls_t *, obj);
	mm_errno_set(0);
	char *string = strdup(ciphers);
	if (string == NULL) {
		mm_errno_set(ENOMEM);
		return -1;
	}
	if (tls->yb_cipher_list)
		free(tls->yb_cipher_list);
	tls->yb_cipher_list = string;
	return 0;
}

MACHINE_API int
yb_machine_tls_set_prefer_server_ciphers(machine_tls_t *obj, int prefer)
{
	mm_tls_t *tls = mm_cast(mm_tls_t *, obj);
	mm_errno_set(0);
	tls->yb_prefer_server_ciphers = prefer;
	return 0;
}

MACHINE_API int yb_machine_tls_set_ecdh_curve(machine_tls_t *obj, char *curve)
{
	mm_tls_t *tls = mm_cast(mm_tls_t *, obj);
	mm_errno_set(0);
	char *string = strdup(curve);
	if (string == NULL) {
		mm_errno_set(ENOMEM);
		return -1;
	}
	if (tls->yb_ecdh_curve)
		free(tls->yb_ecdh_curve);
	tls->yb_ecdh_curve = string;
	return 0;
}

MACHINE_API int
yb_machine_tls_set_dh_params_file(machine_tls_t *obj, char *path)
{
	mm_tls_t *tls = mm_cast(mm_tls_t *, obj);
	mm_errno_set(0);
	char *string = strdup(path);
	if (string == NULL) {
		mm_errno_set(ENOMEM);
		return -1;
	}
	if (tls->yb_dh_params_file)
		free(tls->yb_dh_params_file);
	tls->yb_dh_params_file = string;
	return 0;
}

MACHINE_API int
yb_machine_tls_set_passphrase_command(machine_tls_t *obj, char *command)
{
	mm_tls_t *tls = mm_cast(mm_tls_t *, obj);
	mm_errno_set(0);
	char *string = strdup(command);
	if (string == NULL) {
		mm_errno_set(ENOMEM);
		return -1;
	}
	if (tls->yb_passphrase_command)
		free(tls->yb_passphrase_command);
	tls->yb_passphrase_command = string;
	return 0;
}

MACHINE_API int machine_set_tls(machine_io_t *obj, machine_tls_t *tls,
				uint32_t timeout)
{
	mm_io_t *io = mm_cast(mm_io_t *, obj);
	if (io->tls) {
		mm_errno_set(EINPROGRESS);
		return -1;
	}
	io->tls = mm_cast(mm_tls_t *, tls);
	return mm_tls_handshake(io, timeout);
}

MACHINE_API int machine_set_compression(machine_io_t *obj, char algorithm)
{
	mm_io_t *io = mm_cast(mm_io_t *, obj);
	if (io->zpq_stream) {
		mm_errno_set(EINPROGRESS);
		return -1;
	}

	int impl = mm_zpq_get_algorithm_impl(algorithm);
	if (impl >= 0) {
		io->zpq_stream =
			zpq_create(impl, (mm_zpq_tx_func)mm_io_write,
				   (mm_zpq_rx_func)mm_io_read, obj, NULL, 0);
		return 0;
	}
	return -1;
}

MACHINE_API machine_io_t *machine_io_create(void)
{
	mm_errno_set(0);
	mm_io_t *io = malloc(sizeof(*io));
	if (io == NULL) {
		mm_errno_set(ENOMEM);
		return NULL;
	}
	memset(io, 0, sizeof(*io));
	io->fd = -1;
	mm_tls_init(io);
	return (machine_io_t *)io;
}

MACHINE_API void machine_io_free(machine_io_t *obj)
{
	mm_io_t *io = mm_cast(mm_io_t *, obj);
	mm_errno_set(0);
	mm_tls_free(io);
	mm_compression_free(io);
	free(io);
}

MACHINE_API char *machine_error(machine_io_t *obj)
{
	mm_io_t *io = mm_cast(mm_io_t *, obj);
	if (io->tls_error)
		return io->tls_error_msg;
	int errno_ = mm_errno_get();
	if (errno_)
		return strerror(errno_);
	errno_ = errno;
	if (errno_)
		return strerror(errno_);
	return NULL;
}

MACHINE_API int machine_fd(machine_io_t *obj)
{
	mm_io_t *io = mm_cast(mm_io_t *, obj);
	return io->fd;
}

MACHINE_API int machine_set_nodelay(machine_io_t *obj, int enable)
{
	mm_io_t *io = mm_cast(mm_io_t *, obj);
	mm_errno_set(0);
	io->opt_nodelay = enable;
	if (io->fd != -1) {
		int rc;
		rc = mm_socket_set_nodelay(io->fd, enable);
		if (rc == -1) {
			mm_errno_set(errno);
			return -1;
		}
	}
	return 0;
}

MACHINE_API int machine_set_keepalive(machine_io_t *obj, int enable, int delay,
				      int interval, int probes, int usr_timeout)
{
	mm_io_t *io = mm_cast(mm_io_t *, obj);
	mm_errno_set(0);
	io->opt_keepalive = enable;
	io->opt_keepalive_delay = delay;
	io->opt_keepalive_interval = interval;
	io->opt_keepalive_probes = probes;
	io->opt_keepalive_usr_timeout = usr_timeout;
	if (io->fd != -1) {
		int rc;
		rc = mm_socket_set_keepalive(io->fd, enable, delay, interval,
					     probes, usr_timeout);
		if (rc == -1) {
			mm_errno_set(errno);
			return -1;
		}
	}
	return 0;
}

MACHINE_API int machine_io_attach(machine_io_t *obj)
{
	mm_io_t *io = mm_cast(mm_io_t *, obj);
	mm_errno_set(0);
	if (io->attached) {
		mm_errno_set(EINPROGRESS);
		return -1;
	}
	int rc;
	rc = mm_loop_add(&mm_self->loop, &io->handle, 0);
	if (rc == -1) {
		mm_errno_set(errno);
		return -1;
	}
	io->attached = 1;
	return 0;
}

MACHINE_API int machine_io_detach(machine_io_t *obj)
{
	mm_io_t *io = mm_cast(mm_io_t *, obj);
	mm_errno_set(0);
	if (!io->attached) {
		mm_errno_set(ENOTCONN);
		return -1;
	}
	int rc;
	rc = mm_loop_delete(&mm_self->loop, &io->handle);
	if (rc == -1) {
		mm_errno_set(errno);
		return -1;
	}
	io->attached = 0;
	return 0;
}

MACHINE_API int machine_io_verify(machine_io_t *obj, char *common_name)
{
	mm_io_t *io = mm_cast(mm_io_t *, obj);
	mm_errno_set(0);
	if (io->tls == NULL) {
		mm_errno_set(EINVAL);
		return -1;
	}
	int rc;
	rc = mm_tls_verify_common_name(io, common_name);
	return rc;
}

/*
 * YB: Export the peer's leaf certificate as DER. Returns 0 on success, with
 * *buf left NULL when the peer sent no certificate, and -1 when a certificate
 * was presented but could not be encoded. The caller must free() *buf.
 */
MACHINE_API int yb_machine_io_get_peer_cert_der(machine_io_t *obj,
					     unsigned char **buf, int *len)
{
	mm_io_t *io = mm_cast(mm_io_t *, obj);
	mm_errno_set(0);
	if (io->tls == NULL || io->tls_ssl == NULL) {
		mm_errno_set(EINVAL);
		return -1;
	}
	return yb_mm_tls_get_peer_cert_der(io, buf, len);
}

/*
 * YB: tls-server-end-point hash of the certificate this side presented. buf
 * must have room for EVP_MAX_MD_SIZE (64) bytes. Returns 0 on a cache hit, 1
 * when computed from the session's certificate, and -1 on failure.
 */
MACHINE_API int yb_machine_io_get_server_cert_hash(machine_io_t *obj,
						unsigned char *buf, int *len)
{
	mm_io_t *io = mm_cast(mm_io_t *, obj);
	mm_errno_set(0);
	if (io->tls == NULL || io->tls_ssl == NULL) {
		mm_errno_set(EINVAL);
		return -1;
	}
	return yb_mm_tls_get_server_cert_hash(io, buf, len);
}

/*
 * YB: Protocol version, cipher name and cipher strength in bits of the TLS
 * session on this io. Returns -1 when the io is not using TLS. The strings
 * belong to the TLS session and must not be freed.
 */
MACHINE_API int yb_machine_io_get_tls_session_info(machine_io_t *obj,
						   const char **version,
						   const char **cipher,
						   int *bits)
{
	mm_io_t *io = mm_cast(mm_io_t *, obj);
	mm_errno_set(0);
	if (io->tls == NULL || io->tls_ssl == NULL) {
		mm_errno_set(EINVAL);
		return -1;
	}
	yb_mm_tls_get_session_info(io, version, cipher, bits);
	return 0;
}

int mm_io_socket_set(mm_io_t *io, int fd)
{
	io->fd = fd;
	int rc;
	rc = mm_socket_set_nosigpipe(io->fd, 1);
	if (rc == -1) {
		mm_errno_set(errno);
		return -1;
	}
	rc = mm_socket_set_nonblock(io->fd, 1);
	if (rc == -1) {
		mm_errno_set(errno);
		return -1;
	}
	if (!io->is_unix_socket) {
		if (io->opt_nodelay) {
			rc = mm_socket_set_nodelay(io->fd, 1);
			if (rc == -1) {
				mm_errno_set(errno);
				return -1;
			}
		}
		if (io->opt_keepalive) {
			rc = mm_socket_set_keepalive(
				io->fd, 1, io->opt_keepalive_delay,
				io->opt_keepalive_interval,
				io->opt_keepalive_probes,
				io->opt_keepalive_usr_timeout);
			if (rc == -1) {
				mm_errno_set(errno);
				return -1;
			}
		}
	}
	io->handle.fd = io->fd;
	return 0;
}

int mm_io_socket(mm_io_t *io, struct sockaddr *sa)
{
	if (sa->sa_family == AF_UNIX)
		io->is_unix_socket = 1;
	int fd;
	fd = mm_socket(sa->sa_family, SOCK_STREAM, 0);
	if (fd == -1) {
		mm_errno_set(errno);
		return -1;
	}
	return mm_io_socket_set(io, fd);
}

ssize_t mm_io_write(mm_io_t *io, void *buf, size_t size)
{
	mm_errno_set(0);
	ssize_t rc;
	if (mm_tls_is_active(io))
		rc = mm_tls_write(io, buf, size);
	else
		rc = mm_socket_write(io->fd, buf, size);
	if (rc > 0)
		return rc;
	int errno_ = errno;
	mm_errno_set(errno_);
	if (errno_ == EAGAIN || errno_ == EWOULDBLOCK || errno_ == EINTR)
		return -1;
	io->connected = 0;
	return -1;
}

ssize_t mm_io_read(mm_io_t *io, void *buf, size_t size)
{
	mm_errno_set(0);
	ssize_t rc;
	if (mm_tls_is_active(io))
		rc = mm_tls_read(io, buf, size);
	else
		rc = mm_socket_read(io->fd, buf, size);

	if (rc > 0) {
		return rc;
	}
	if (rc < 0) {
		int errno_ = errno;
		mm_errno_set(errno_);
		if (errno_ == EAGAIN || errno_ == EWOULDBLOCK ||
		    errno_ == EINTR)
			return -1;
	}
	/* error of eof */
	io->connected = 0;
	return rc;
}

MACHINE_API int yb_machine_io_is_socket_closed(machine_io_t *obj)
{
	mm_io_t *io = mm_cast(mm_io_t *, obj);
	int socket_fd = io->fd;
	char buffer[1];
	ssize_t result = recv(socket_fd, buffer, sizeof(buffer),
			      MSG_PEEK | MSG_DONTWAIT);
	if (result == 0) {
		/* Client has closed the connection */
		return 1;
	} else if (result < 0) {
		if (errno == EAGAIN || errno == EWOULDBLOCK) {
			/* No data available, but the socket is still open */
			return 0;
		} else {
			/* An error occurred, likely the socket is closed */
			return 1;
		}
	}
	/* Data is available, socket is still open */
	return 0;
}

MACHINE_API int machine_io_poll(machine_io_t *obj)
{
	/* no need to check IN/OUT - we call read/write before awaiting anyway */

	mm_io_t *io = mm_cast(mm_io_t *, obj);
	if (!io->attached) {
		mm_errno_set(ENOTCONN);
		return -1;
	}

	mm_fd_t *fd = &io->handle;

	struct pollfd pfd;
	memset(&pfd, 0, sizeof(struct pollfd));
	pfd.fd = fd->fd;
	pfd.events = POLLERR | POLLHUP | POLLRDHUP;

	int rc = poll(&pfd, 1, 0);
	if (rc < 0) {
		mm_errno_set(errno);
		return rc;
	}

	if (rc == 0) {
		/* no events, ok */
		return 0;
	}

	assert(rc == 1);

	int events = pfd.revents;
	int err = events & POLLERR;
	int close = events & POLLHUP || events & POLLRDHUP;

	/*
	 * YB: this machinarium has no on_err/on_close fd handlers, so mark the
	 * io disconnected directly, as mm_io_read/mm_io_write do on error/eof.
	 */
	if (err || close) {
		io->connected = 0;
	}

	return 0;
}
