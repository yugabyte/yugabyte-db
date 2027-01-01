/*
 * YB: Building the server SSL_CTX from a passphrase-protected key, with
 * ssl_passphrase_command supplying the passphrase. A command the pooler cannot
 * use must be reported to the caller and must not end the process.
 */

#include <machinarium.h>
#include <odyssey_test.h>

#include <stdio.h>
#include <stdlib.h>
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
 * The context cache is keyed by the machine_tls_t address, so the handle is
 * deliberately not freed: a later one could otherwise reuse its address and
 * hit the cache.
 */
static int yb_build_context(char *command)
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
	test(rc == 0 || err[0] != '\0');
	return rc;
}

static void yb_test_passphrase(void *arg)
{
	(void)arg;
	test(yb_build_context("echo dummy%%passphrase") == 0);
	test(yb_build_context("echo wrong") == -1);
	test(yb_build_context("exit 3") == -1);
	/* unsupported placeholder, and a '%' with nothing after it */
	test(yb_build_context("echo %x") == -1);
	test(yb_build_context("echo dummy%") == -1);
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
