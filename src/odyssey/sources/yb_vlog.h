/*-------------------------------------------------------------------------
 *
 * yb_vlog.h
 * VLOG-style debug logging. yb_od_vlog(N, ...) logs when the verbosity of
 * the calling source file is at least N: its yb_log_vmodule entry if one
 * matches, else yb_log_verbosity. It is gated independently of log_debug, and
 * the message arguments are evaluated only when the line is logged.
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
 *	  sources/yb_vlog.h
 *
 *-------------------------------------------------------------------------
 */
#ifndef YB_VLOG_H
#define YB_VLOG_H

typedef struct {
	const char *file;
	_Atomic int verbosity;
	_Atomic unsigned int epoch;
} yb_od_vlog_site_t;

extern _Atomic unsigned int yb_od_vlog_epoch;

extern int yb_od_vlog_validate_vmodule(const char *vmodule);
extern int yb_od_vlog_configure(int verbosity, const char *vmodule);
extern int yb_od_vlog_site_resolve(yb_od_vlog_site_t *site);
extern void yb_od_vlog_write(od_logger_t *, const char *file, int line,
			     void *client, void *server, char *fmt, ...)
	__attribute__((format(printf, 6, 7)));

__attribute__((unused)) static yb_od_vlog_site_t yb_od_vlog_site = {
	__BASE_FILE__, 0, 0
};

static inline int yb_od_vlog_site_verbosity(yb_od_vlog_site_t *site)
{
	if (od_unlikely(site->epoch != yb_od_vlog_epoch))
		return yb_od_vlog_site_resolve(site);
	return site->verbosity;
}

#define YB_OD_VLOG_IS_ON(verbosity) \
	((verbosity) <= yb_od_vlog_site_verbosity(&yb_od_vlog_site))

#define yb_od_vlog(verbosity, logger, client, server, ...)               \
	do {                                                             \
		if (od_unlikely(YB_OD_VLOG_IS_ON(verbosity)))            \
			yb_od_vlog_write(logger, __FILE__, __LINE__,     \
					 client, server, __VA_ARGS__);   \
	} while (0)

#endif /* YB_VLOG_H */
