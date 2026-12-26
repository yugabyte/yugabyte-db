/*
 * YB: Postgres functions that be-secure-openssl.c calls when built for
 * Connection Manager, which cannot link the backend files that define them.
 *
 * Unlike the rest of machinarium, this file includes the Postgres headers that
 * declare these functions, so a definition that no longer matches its
 * declaration fails to compile.  Without that, a changed signature still links
 * and the arguments are silently misread.
 */

#include "postgres.h"

#include <sys/stat.h>
#include <unistd.h>

#include "libpq/libpq.h"
#include "storage/fd.h"
#include "utils/guc.h"

/* Defined in yb_pg_tls_link_support.h, which needs machinarium's types. */
extern void yb_pg_tls_report_error(const char *fmt, ...)
	pg_attribute_printf(1, 2);
extern const char *yb_pg_tls_config_option(const char *name);

FILE *AllocateFile(const char *name, const char *mode)
{
	return fopen(name, mode);
}

int FreeFile(FILE *file)
{
	return fclose(file);
}

const char *GetConfigOption(const char *name, bool missing_ok,
			    bool restrict_privileged)
{
	(void)missing_ok;
	(void)restrict_privileged;
	return yb_pg_tls_config_option(name);
}

/* Counterpart of run_ssl_passphrase_command() in be-secure-common.c. */
int run_ssl_passphrase_command(const char *cmd, const char *prompt,
			       bool is_server_start, char *buf, int size)
{
	char command[4096];
	const char *src;
	size_t n = 0;
	FILE *fh;
	size_t len;

	(void)is_server_start;
	if (size <= 0)
		return 0;
	buf[0] = '\0';
	if (cmd == NULL || cmd[0] == '\0')
		return 0;
	if (prompt == NULL)
		prompt = "";

	for (src = cmd; *src; src++) {
		if (src[0] == '%' && src[1] == 'p') {
			size_t plen = strlen(prompt);
			if (n + plen + 1 > sizeof(command))
				goto too_long;
			memcpy(command + n, prompt, plen);
			n += plen;
			src++;
		} else if (src[0] == '%' && src[1] == '%') {
			if (n + 2 > sizeof(command))
				goto too_long;
			command[n++] = '%';
			src++;
		} else {
			if (n + 2 > sizeof(command))
				goto too_long;
			command[n++] = *src;
		}
	}
	command[n] = '\0';

	fh = popen(command, "r");
	if (fh == NULL) {
		yb_pg_tls_report_error(
			"could not execute ssl_passphrase_command");
		return 0;
	}
	/* No output is not an error by itself; the exit status decides. */
	if (!fgets(buf, size, fh) && ferror(fh)) {
		explicit_bzero(buf, size);
		pclose(fh);
		yb_pg_tls_report_error(
			"could not read from ssl_passphrase_command");
		return 0;
	}
	if (pclose(fh) != 0) {
		explicit_bzero(buf, size);
		yb_pg_tls_report_error("ssl_passphrase_command failed");
		return 0;
	}

	len = strlen(buf);
	while (len > 0 && (buf[len - 1] == '\n' || buf[len - 1] == '\r'))
		buf[--len] = '\0';
	return (int)len;

too_long:
	yb_pg_tls_report_error("ssl_passphrase_command is too long");
	return 0;
}

/* Counterpart of check_ssl_key_file_permissions() in be-secure-common.c. */
bool check_ssl_key_file_permissions(const char *ssl_key_file,
				    bool isServerStart)
{
	struct stat buf;

	(void)isServerStart;
	if (stat(ssl_key_file, &buf) != 0) {
		yb_pg_tls_report_error(
			"could not access private key file \"%s\": %s",
			ssl_key_file, strerror(errno));
		return false;
	}
	if (!S_ISREG(buf.st_mode)) {
		yb_pg_tls_report_error(
			"private key file \"%s\" is not a regular file",
			ssl_key_file);
		return false;
	}
#if !defined(WIN32) && !defined(__CYGWIN__)
	if (buf.st_uid != geteuid() && buf.st_uid != 0) {
		yb_pg_tls_report_error(
			"private key file \"%s\" must be owned by the database user or root",
			ssl_key_file);
		return false;
	}
	if ((buf.st_uid == geteuid() && buf.st_mode & (S_IRWXG | S_IRWXO)) ||
	    (buf.st_uid == 0 && buf.st_mode & (S_IWGRP | S_IXGRP | S_IRWXO))) {
		yb_pg_tls_report_error(
			"private key file \"%s\" has group or world access; "
			"file must have permissions u=rw (0600) or less if owned by the "
			"database user, or permissions u=rw,g=r (0640) or less if owned by root",
			ssl_key_file);
		return false;
	}
#endif
	return true;
}
