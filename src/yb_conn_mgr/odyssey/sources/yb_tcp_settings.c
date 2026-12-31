/*-------------------------------------------------------------------------
 *
 * yb_tcp_settings.c
 * Apply the tcp_* settings Postgres reports to the client's socket.
 *
 * A backend talks to Connection Manager over a unix socket, so Postgres cannot
 * apply tcp_keepalives_* and tcp_user_timeout to the client's TCP connection.
 * It reports their values instead, at login and when they change.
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
 *	  sources/yb_tcp_settings.c
 *
 *-------------------------------------------------------------------------
 */

#include <kiwi.h>
#include <machinarium.h>
#include <odyssey.h>

#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>

static const struct {
	const char *name;
	int option;
} yb_tcp_settings[YB_TCP_SETTING_COUNT] = {
	[YB_TCP_KEEPALIVES_IDLE] = { "tcp_keepalives_idle", TCP_KEEPIDLE },
	[YB_TCP_KEEPALIVES_INTERVAL] = { "tcp_keepalives_interval",
					 TCP_KEEPINTVL },
	[YB_TCP_KEEPALIVES_COUNT] = { "tcp_keepalives_count", TCP_KEEPCNT },
	[YB_TCP_USER_TIMEOUT] = { "tcp_user_timeout", TCP_USER_TIMEOUT },
};

/*
 * Record the configured values once od_system_server() has set all of them on the
 * socket it accepted, so that a reported value equal to them costs no system
 * call.
 */
void yb_client_init_tcp_settings(od_client_t *client, const od_config_t *config)
{
	client->yb_tcp_keepalive_enabled = true;
	client->yb_tcp_settings[YB_TCP_KEEPALIVES_IDLE] = config->keepalive;
	client->yb_tcp_settings[YB_TCP_KEEPALIVES_INTERVAL] =
		config->keepalive_keep_interval;
	client->yb_tcp_settings[YB_TCP_KEEPALIVES_COUNT] =
		config->keepalive_probes;
	client->yb_tcp_settings[YB_TCP_USER_TIMEOUT] =
		config->keepalive_usr_timeout;
}

/*
 * The operating system's default for the option, read from a new socket because
 * the client's socket already has the option set.
 */
static int yb_get_default_tcp_option(int option, int *value)
{
	socklen_t len = sizeof(*value);
	int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (fd == -1)
		return -1;

	int rc = getsockopt(fd, IPPROTO_TCP, option, value, &len);
	int saved_errno = errno;
	close(fd);
	errno = saved_errno;
	return rc;
}

/*
 * Keepalive is off only if ysql_conn_mgr_tcp_keepalive is 0 and Postgres has no
 * value for any of the settings.
 */
static bool yb_client_needs_keepalive(const od_instance_t *instance,
				      const od_client_t *client)
{
	if (instance->config.keepalive > 0)
		return true;
	for (int i = 0; i < YB_TCP_SETTING_COUNT; i++) {
		if (client->yb_tcp_settings[i] != 0)
			return true;
	}
	return false;
}

/*
 * Apply a value Postgres reported. Does nothing if name is not one of the tcp_*
 * settings. As in Postgres, 0 means the operating system's default, and a value
 * the kernel rejects is logged and leaves the socket as it was.
 */
void yb_client_apply_tcp_setting(od_instance_t *instance, od_client_t *client,
				 const char *name, const char *value)
{
	int setting = 0;
	while (setting < YB_TCP_SETTING_COUNT &&
	       strcmp(yb_tcp_settings[setting].name, name) != 0)
		setting++;
	if (setting == YB_TCP_SETTING_COUNT)
		return;

	char *end;
	errno = 0;
	long new_value = strtol(value, &end, 10);
	if (end == value || *end != '\0' || errno != 0 || new_value < 0 ||
	    new_value > INT_MAX) {
		od_error(&instance->logger, "tcp settings", client, NULL,
			 "failed to parse %s: %s", name, value);
		return;
	}

	if (client->yb_tcp_settings[setting] == new_value)
		return;

	int fd = machine_fd(client->io.io);
	int domain;
	socklen_t len = sizeof(domain);
	if (getsockopt(fd, SOL_SOCKET, SO_DOMAIN, &domain, &len) == -1 ||
	    domain == AF_UNIX)
		return;

	int option = yb_tcp_settings[setting].option;
	int option_value = (int)new_value;
	if ((option_value == 0 &&
	     yb_get_default_tcp_option(option, &option_value) == -1) ||
	    setsockopt(fd, IPPROTO_TCP, option, &option_value,
		       sizeof(option_value)) == -1) {
		od_error(&instance->logger, "tcp settings", client, NULL,
			 "failed to set %s to %ld: %s", name, new_value,
			 strerror(errno));
		return;
	}
	client->yb_tcp_settings[setting] = (int)new_value;
	od_debug(&instance->logger, "tcp settings", client, NULL,
		 "set %s to %d", name, option_value);

	int enable = yb_client_needs_keepalive(instance, client);
	if (enable == client->yb_tcp_keepalive_enabled)
		return;
	if (setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &enable, sizeof(enable)) ==
	    -1)
		od_error(&instance->logger, "tcp settings", client, NULL,
			 "failed to set SO_KEEPALIVE to %d: %s", enable,
			 strerror(errno));
	else
		client->yb_tcp_keepalive_enabled = enable;
}
