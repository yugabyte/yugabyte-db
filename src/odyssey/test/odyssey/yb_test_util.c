/*-------------------------------------------------------------------------
 *
 * yb_test_util.c
 * Helpers for the unit tests of the connection manager's own code, and stubs
 * for what it calls, so that it can be linked without the whole pooler.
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
 *	  test/odyssey/yb_test_util.c
 *
 *-------------------------------------------------------------------------
 */

#include "odyssey.h"
#include <odyssey_test.h>

#include <sys/socket.h>
#include <sys/un.h>

#include "yb_test_util.h"

int64_t yb_test_expired_lcv;

int yb_test_connect(od_io_t *io)
{
	struct sockaddr_un sa = { .sun_family = AF_UNIX,
				  .sun_path = "_yb_test_socket" };
	int listener = socket(AF_UNIX, SOCK_STREAM, 0);
	test(listener != -1);
	unlink(sa.sun_path);
	test(bind(listener, (struct sockaddr *)&sa, sizeof(sa)) == 0);
	test(listen(listener, 1) == 0);

	machine_io_t *machine_io = machine_io_create();
	test(machine_io != NULL);
	test(od_io_prepare(io, machine_io, 8192) == 0);
	test(machine_connect(machine_io, (struct sockaddr *)&sa, UINT32_MAX) ==
	     0);
	int peer = accept(listener, NULL, NULL);
	test(peer != -1);

	close(listener);
	unlink(sa.sun_path);
	return peer;
}

void yb_test_run_in_machine(machine_coroutine_t coroutine)
{
	machinarium_init();
	int id = machine_create("test", coroutine, NULL);
	test(id != -1);
	test(machine_wait(id) != -1);
	machinarium_free();
}

/* Stubs */

void yb_od_router_expire_stale_lcv_servers(od_router_t *router
					   __attribute__((unused)),
					   int64_t new_logical_client_version)
{
	yb_test_expired_lcv = new_logical_client_version;
}

void od_logger_write(od_logger_t *logger __attribute__((unused)),
		     od_logger_level_t level __attribute__((unused)),
		     char *context __attribute__((unused)),
		     void *client __attribute__((unused)),
		     void *server __attribute__((unused)),
		     char *fmt __attribute__((unused)),
		     va_list args __attribute__((unused)))
{
}

int od_getpeername(machine_io_t *io __attribute__((unused)), char *buf,
		   int size __attribute__((unused)),
		   int add_addr __attribute__((unused)),
		   int add_port __attribute__((unused)))
{
	buf[0] = '\0';
	return 0;
}

char *yb_encode_client_cert(od_client_t *client __attribute__((unused)),
			    int *arg_len __attribute__((unused)))
{
	return NULL;
}

char *yb_encode_server_cert_hash(od_client_t *client __attribute__((unused)),
				 int *encoded_cert_len __attribute__((unused)))
{
	return NULL;
}

/* The tests don't have the backend send packets that lead to these */
int yb_handle_oid_pkt_client(od_instance_t *instance __attribute__((unused)),
			     od_client_t *client __attribute__((unused)),
			     machine_msg_t *msg __attribute__((unused)))
{
	abort();
}

int od_frontend_fatal(od_client_t *client __attribute__((unused)),
		      char *code __attribute__((unused)),
		      char *fmt __attribute__((unused)), ...)
{
	abort();
}

int od_frontend_fatal_forward(od_client_t *client __attribute__((unused)),
			      char *code __attribute__((unused)),
			      char *fmt __attribute__((unused)), ...)
{
	abort();
}
