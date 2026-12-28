/*-------------------------------------------------------------------------
 *
 * yb_tcp_settings.h
 * Apply the tcp_* settings Postgres reports to the client's socket.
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
 *	  sources/yb_tcp_settings.h
 *
 *-------------------------------------------------------------------------
 */

#ifndef YB_TCP_SETTINGS_H
#define YB_TCP_SETTINGS_H

extern void yb_client_init_tcp_settings(od_client_t *client,
					const od_config_t *config);

extern void yb_client_apply_tcp_setting(od_instance_t *instance,
					od_client_t *client, const char *name,
					const char *value);

#endif /* YB_TCP_SETTINGS_H */
