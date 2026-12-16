/*
 * Odyssey.
 *
 * Scalable PostgreSQL connection pooler.
 */

#include <kiwi.h>
#include <machinarium.h>
#include <odyssey.h>

od_tls_opts_t *od_tls_opts_alloc(void)
{
	od_tls_opts_t *opts = malloc(sizeof(od_tls_opts_t));
	if (opts == NULL) {
		return NULL;
	}

	memset(opts, 0, sizeof(od_tls_opts_t));
	return opts;
}

/*
 * YB: Deep-copy src into dst, including the yb_tls_* fields. On failure dst is left untouched.
 */
od_retcode_t od_tls_opts_copy(od_tls_opts_t *dst, od_tls_opts_t *src)
{
	od_tls_opts_t *copy;
	od_tls_opts_t old;

	copy = od_tls_opts_alloc();
	if (copy == NULL)
		return NOT_OK_RESPONSE;

	copy->tls_mode = src->tls_mode;
	copy->yb_tls_prefer_server_ciphers = src->yb_tls_prefer_server_ciphers;

	if (src->tls) {
		copy->tls = strdup(src->tls);
		if (copy->tls == NULL)
			goto error;
	}
	if (src->tls_ca_file) {
		copy->tls_ca_file = strdup(src->tls_ca_file);
		if (copy->tls_ca_file == NULL)
			goto error;
	}
	if (src->tls_key_file) {
		copy->tls_key_file = strdup(src->tls_key_file);
		if (copy->tls_key_file == NULL)
			goto error;
	}
	if (src->tls_cert_file) {
		copy->tls_cert_file = strdup(src->tls_cert_file);
		if (copy->tls_cert_file == NULL)
			goto error;
	}
	if (src->tls_protocols) {
		copy->tls_protocols = strdup(src->tls_protocols);
		if (copy->tls_protocols == NULL)
			goto error;
	}
	if (src->yb_tls_max_protocol_version) {
		copy->yb_tls_max_protocol_version =
			strdup(src->yb_tls_max_protocol_version);
		if (copy->yb_tls_max_protocol_version == NULL)
			goto error;
	}
	if (src->yb_tls_ecdh_curve) {
		copy->yb_tls_ecdh_curve = strdup(src->yb_tls_ecdh_curve);
		if (copy->yb_tls_ecdh_curve == NULL)
			goto error;
	}
	if (src->yb_tls_dh_params_file) {
		copy->yb_tls_dh_params_file =
			strdup(src->yb_tls_dh_params_file);
		if (copy->yb_tls_dh_params_file == NULL)
			goto error;
	}
	if (src->yb_tls_crl_file) {
		copy->yb_tls_crl_file = strdup(src->yb_tls_crl_file);
		if (copy->yb_tls_crl_file == NULL)
			goto error;
	}
	if (src->yb_tls_crl_dir) {
		copy->yb_tls_crl_dir = strdup(src->yb_tls_crl_dir);
		if (copy->yb_tls_crl_dir == NULL)
			goto error;
	}
	if (src->yb_tls_cipher_list) {
		copy->yb_tls_cipher_list = strdup(src->yb_tls_cipher_list);
		if (copy->yb_tls_cipher_list == NULL)
			goto error;
	}
	if (src->yb_tls_passphrase_command) {
		copy->yb_tls_passphrase_command =
			strdup(src->yb_tls_passphrase_command);
		if (copy->yb_tls_passphrase_command == NULL)
			goto error;
	}

	/* Hand dst the new strings and let copy carry the old ones to the free below. */
	old = *dst;
	*dst = *copy;
	*copy = old;
	od_tls_opts_free(copy);
	return OK_RESPONSE;
error:
	od_tls_opts_free(copy);
	return NOT_OK_RESPONSE;
}

od_retcode_t od_tls_opts_free(od_tls_opts_t *opts)
{
	if (opts->tls) {
		free(opts->tls);
	}

	if (opts->tls_ca_file) {
		free(opts->tls_ca_file);
	}

	if (opts->tls_key_file) {
		free(opts->tls_key_file);
	}

	if (opts->tls_cert_file) {
		free(opts->tls_cert_file);
	}

	if (opts->tls_protocols) {
		free(opts->tls_protocols);
	}

	/* YB: Free up tls fields if set */

	if (opts->yb_tls_max_protocol_version) {
		free(opts->yb_tls_max_protocol_version);
	}

	if (opts->yb_tls_ecdh_curve) {
		free(opts->yb_tls_ecdh_curve);
	}

	if (opts->yb_tls_dh_params_file) {
		free(opts->yb_tls_dh_params_file);
	}

	if (opts->yb_tls_crl_file) {
		free(opts->yb_tls_crl_file);
	}

	if (opts->yb_tls_crl_dir) {
		free(opts->yb_tls_crl_dir);
	}

	if (opts->yb_tls_cipher_list) {
		free(opts->yb_tls_cipher_list);
	}

	if (opts->yb_tls_passphrase_command) {
		free(opts->yb_tls_passphrase_command);
	}

	free(opts);
	return OK_RESPONSE;
}
