/*-------------------------------------------------------------------------
 *
 * yb_test_auth_passthrough.c
 * Unit tests for yb_auth_frontend_passthrough().
 *
 * Copyright (c) YugabyteDB, Inc.
 *
 * Licensed under the Apache License, Version 2.0 (the "License"); you may not
 * use this file except in compliance with the License.  You may obtain a copy
 * of the License at
 *
 * http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS, WITHOUT
 * WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.  See the
 * License for the specific language governing permissions and limitations
 * under the License.
 *
 * IDENTIFICATION
 *	  test/odyssey/yb_test_auth_passthrough.c
 *
 *-------------------------------------------------------------------------
 */

#include "odyssey.h"
#include <odyssey_test.h>

#include <signal.h>
#include <sys/socket.h>

#include "yb_test_util.h"

typedef struct {
	od_instance_t *instance;
	od_global_t global;
	od_config_listen_t *config_listen;
	od_route_t *route;
	od_client_t *client;
	od_server_t *server;
	/* The other ends of the client's and the server's sockets */
	int client_fd;
	int backend_fd;
} fixture_t;

static void set_startup_var(kiwi_var_t *var, char *value)
{
	var->value = var->value_buf;
	test(yb_kiwi_var_set(var, value, strlen(value) + 1) == 0);
}

static void fixture_init(fixture_t *f)
{
	memset(f, 0, sizeof(*f));
	f->instance = calloc(1, sizeof(*f->instance));
	f->config_listen = calloc(1, sizeof(*f->config_listen));
	f->route = calloc(1, sizeof(*f->route));
	f->client = calloc(1, sizeof(*f->client));
	f->server = calloc(1, sizeof(*f->server));
	test(f->instance != NULL && f->config_listen != NULL &&
	     f->route != NULL && f->client != NULL && f->server != NULL);

	f->global.instance = f->instance;
	/* Fail the test instead of hanging */
	f->config_listen->client_login_timeout = 10000;

	f->client->global = &f->global;
	f->client->config_listen = f->config_listen;
	f->client->server = f->server;
	set_startup_var(&f->client->startup.user, "u1");
	set_startup_var(&f->client->startup.database, "db1");
	f->client_fd = yb_test_connect(&f->client->io);

	f->server->global = &f->global;
	f->server->route = f->route;
	f->server->client = f->client;
	f->backend_fd = yb_test_connect(&f->server->io);
}

static void fixture_free(fixture_t *f)
{
	if (f->client_fd != -1)
		close(f->client_fd);
	close(f->backend_fd);
	od_io_close(&f->client->io);
	od_io_free(&f->client->io);
	od_io_close(&f->server->io);
	od_io_free(&f->server->io);
	yb_kiwi_vars_free(&f->client->yb_vars_startup);
	yb_kiwi_vars_free(&f->client->yb_vars_reported);
	free(f->client);
	free(f->server);
	free(f->route);
	free(f->config_listen);
	free(f->instance);
}

/* Have the backend send a packet. A string literal's NUL is not sent. */
static void backend_send(fixture_t *f, char type, const char *body, int len)
{
	char packet[256];
	char *pos = packet;

	test(sizeof(kiwi_header_t) + len <= sizeof(packet));
	kiwi_write8(&pos, type);
	kiwi_write32(&pos, sizeof(uint32_t) + len);
	kiwi_write(&pos, (char *)body, len);
	test(write(f->backend_fd, packet, pos - packet) == pos - packet);
}
#define BACKEND_SEND(f, type, body) \
	backend_send(f, type, body, sizeof(body) - 1)

#define AUTH_OK "\0\0\0\0"
#define NOTICE "SNOTICE\0" "C00000\0" "Mhello\0" "\0"
/* Flags: reported to the client, and set by its startup packet */
#define DATESTYLE_PARAM "DateStyle\0ISO\0\x03"
/* Flags: reported to the client */
#define TIMEZONE_PARAM "TimeZone\0UTC\0\x01"
/* No flags */
#define LCV_PARAM YB_LOGICAL_CLIENT_VERSION_STR "\0" "5\0" "\0"

/* Check the next packet that the client received */
static void client_expect(fixture_t *f, char type, const char *body, int len)
{
	char packet[256];
	int size = sizeof(kiwi_header_t) + len;

	test(size <= (int)sizeof(packet));
	test(recv(f->client_fd, packet, size, MSG_DONTWAIT) == size);
	test(packet[0] == type);
	test(ntohl(((kiwi_header_t *)packet)->len) == sizeof(uint32_t) + len);
	test(memcmp(packet + sizeof(kiwi_header_t), body, len) == 0);
}
#define CLIENT_EXPECT(f, type, body) \
	client_expect(f, type, body, sizeof(body) - 1)

static void client_expect_no_more(fixture_t *f)
{
	char c;
	test(recv(f->client_fd, &c, 1, MSG_DONTWAIT) == -1);
	test(errno == EAGAIN || errno == EWOULDBLOCK);
}

/*
 * The backend goes back to the pool after this, so it must not be left with
 * packets that the next authentication would read.
 */
static bool backend_is_drained(fixture_t *f)
{
	char c;
	return !f->server->offline &&
	       od_readahead_unread(&f->server->io.readahead) == 0 &&
	       machine_read_raw(f->server->io.io, &c, 1) == -1;
}

#define PASSTHROUGH_TEST(name)                            \
	static void name##_coroutine(void *arg);          \
	void odyssey_test_yb_passthrough_##name(void)     \
	{                                                 \
		yb_test_run_in_machine(name##_coroutine); \
	}                                                 \
	static void name##_coroutine(void *arg __attribute__((unused)))

PASSTHROUGH_TEST(login)
{
	fixture_t f;
	fixture_init(&f);
	BACKEND_SEND(&f, 'R', AUTH_OK);
	BACKEND_SEND(&f, 'r', DATESTYLE_PARAM);
	BACKEND_SEND(&f, 'r', LCV_PARAM);
	BACKEND_SEND(&f, 'r', TIMEZONE_PARAM);
	BACKEND_SEND(&f, 'Z', "I");

	test(yb_auth_frontend_passthrough(f.client, f.server) == 0);

	/*
	 * The version is only for the connection manager, and ReadyForQuery is
	 * sent later by the frontend.
	 */
	CLIENT_EXPECT(&f, 'R', AUTH_OK);
	CLIENT_EXPECT(&f, 'S', "DateStyle\0ISO\0");
	CLIENT_EXPECT(&f, 'S', "TimeZone\0UTC\0");
	client_expect_no_more(&f);
	test(f.client->yb_vars_reported.size == 2);
	test(f.client->yb_vars_startup.size == 1);
	test(f.client->yb_logical_client_version == 5);
	test(yb_test_expired_lcv == 5);
	test(backend_is_drained(&f));
	fixture_free(&f);
}

PASSTHROUGH_TEST(notice_keeps_order)
{
	fixture_t f;
	fixture_init(&f);
	BACKEND_SEND(&f, 'R', AUTH_OK);
	BACKEND_SEND(&f, 'r', DATESTYLE_PARAM);
	BACKEND_SEND(&f, 'N', NOTICE);
	BACKEND_SEND(&f, 'r', TIMEZONE_PARAM);
	BACKEND_SEND(&f, 'Z', "I");

	test(yb_auth_frontend_passthrough(f.client, f.server) == 0);

	CLIENT_EXPECT(&f, 'R', AUTH_OK);
	CLIENT_EXPECT(&f, 'S', "DateStyle\0ISO\0");
	CLIENT_EXPECT(&f, 'N', NOTICE);
	CLIENT_EXPECT(&f, 'S', "TimeZone\0UTC\0");
	client_expect_no_more(&f);
	test(backend_is_drained(&f));
	fixture_free(&f);
}

PASSTHROUGH_TEST(client_gone)
{
	fixture_t f;
	fixture_init(&f);
	/* As in Odyssey, the write should fail instead of raising a signal */
	signal(SIGPIPE, SIG_IGN);
	close(f.client_fd);
	f.client_fd = -1;
	BACKEND_SEND(&f, 'R', AUTH_OK);
	BACKEND_SEND(&f, 'r', DATESTYLE_PARAM);
	BACKEND_SEND(&f, 'r', TIMEZONE_PARAM);
	BACKEND_SEND(&f, 'Z', "I");

	test(yb_auth_frontend_passthrough(f.client, f.server) == -1);

	test(f.client->yb_vars_reported.size == 0);
	test(f.client->yb_vars_startup.size == 0);
	test(backend_is_drained(&f));
	fixture_free(&f);
}
