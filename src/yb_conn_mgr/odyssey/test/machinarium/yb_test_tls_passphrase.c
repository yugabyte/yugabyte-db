/*
 * YB: Building the server SSL_CTX from a passphrase-protected key, with
 * ssl_passphrase_command supplying the passphrase. A command the pooler cannot
 * use must be reported to the caller and must not end the process.
 */

#include <machinarium.h>
#include <odyssey_test.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <openssl/evp.h>
#include <openssl/pem.h>

#define YB_TEST_PASSPHRASE "dummy%passphrase"

static char yb_key_path[] = "/tmp/yb_test_tls_passphrase_XXXXXX";

static void yb_write_encrypted_key(void)
{
	FILE *in = fopen("./machinarium/server.key", "r");
	test(in != NULL);
	EVP_PKEY *key = PEM_read_PrivateKey(in, NULL, NULL, NULL);
	test(key != NULL);
	fclose(in);

	/* mkstemp() creates the file with mode 0600, as be_tls_init() requires. */
	int fd = mkstemp(yb_key_path);
	test(fd != -1);
	FILE *out = fdopen(fd, "w");
	test(out != NULL);
	test(PEM_write_PKCS8PrivateKey(out, key, EVP_aes_256_cbc(),
				       YB_TEST_PASSPHRASE,
				       (int)strlen(YB_TEST_PASSPHRASE), NULL,
				       NULL) == 1);
	test(fclose(out) == 0);
	EVP_PKEY_free(key);
}

/*
 * A built context is cached by the address of its machine_tls_t, so that handle
 * is returned for the caller to keep until all others have been created: one
 * that reused its address would hit the cache. A failed build is not cached.
 */
static machine_tls_t *yb_build_context(char *command, int expected_rc,
				       const char *expected_error)
{
	machine_tls_t *tls = machine_tls_create();
	test(tls != NULL);
	test(machine_tls_set_verify(tls, "none") == 0);
	test(machine_tls_set_cert_file(tls, "./machinarium/server.crt") == 0);
	test(machine_tls_set_key_file(tls, yb_key_path) == 0);
	test(yb_machine_tls_set_cipher_list(tls, "HIGH:!aNULL") == 0);
	test(yb_machine_tls_set_ecdh_curve(tls, "prime256v1") == 0);
	test(yb_machine_tls_set_passphrase_command(tls, command) == 0);

	char err[512] = "";
	int rc = yb_machine_tls_validate_server_context(tls, err, sizeof(err));
	printf("command \"%s\": rc %d, error \"%s\"\n", command, rc, err);
	test(rc == expected_rc);
	test(strstr(err, expected_error) != NULL);
	return tls;
}

static void yb_check_build_fails(char *command, const char *expected_error)
{
	machine_tls_free(yb_build_context(command, -1, expected_error));
}

static void yb_test_passphrase(void *arg)
{
	(void)arg;
	machine_tls_t *cached =
		yb_build_context("echo dummy%%passphrase", 0, "");

	yb_check_build_fails("echo wrong", "could not load private key file");
	yb_check_build_fails("exit 3", "command \"exit 3\" failed");
	/* unsupported placeholder, and a '%' with nothing after it */
	yb_check_build_fails("echo %x",
			     "\"ssl_passphrase_command\": \"echo %x\": "
			     "String contains unexpected placeholder \"%x\"");
	yb_check_build_fails("echo dummy%",
			     "\"ssl_passphrase_command\": \"echo dummy%\": "
			     "String ends unexpectedly");

	machine_tls_free(cached);
}

void machinarium_test_yb_tls_passphrase(void)
{
	machinarium_init();
	yb_write_encrypted_key();

	int id = machine_create("test", yb_test_passphrase, NULL);
	test(id != -1);
	int rc = machine_wait(id);
	test(rc != -1);

	unlink(yb_key_path);
	machinarium_free();
}
