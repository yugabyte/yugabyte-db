/*-------------------------------------------------------------------------
 *
 * yb_vlog.c
 * VLOG-style debug logging for Ysql Connection Manager.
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
 *	  sources/yb_vlog.c
 *
 *-------------------------------------------------------------------------
 */

#include <fnmatch.h>
#include <pthread.h>

#include <kiwi.h>
#include <machinarium.h>
#include <odyssey.h>

/* Replaced as a whole on config reload. */
typedef struct {
	char *pattern;
	int verbosity;
} yb_od_vlog_module_t;

_Atomic unsigned int yb_od_vlog_epoch = 1;

static pthread_mutex_t yb_od_vlog_mu = PTHREAD_MUTEX_INITIALIZER;
static int yb_od_vlog_verbosity = 0;
static yb_od_vlog_module_t *yb_od_vlog_modules = NULL;
static int yb_od_vlog_modules_count = 0;

static void yb_od_vlog_modules_free(yb_od_vlog_module_t *modules, int count)
{
	for (int i = 0; i < count; i++)
		free(modules[i].pattern);
	free(modules);
}

/*
 * Parses "<pattern>=<verbosity>[,...]". With modules == NULL it only
 * validates. A pattern is a glob over [A-Za-z0-9_.-], a verbosity is one
 * digit.
 */
static int yb_od_vlog_parse_vmodule(const char *vmodule,
				    yb_od_vlog_module_t **modules, int *count)
{
	int capacity = 1;
	for (const char *pos = vmodule; *pos; pos++)
		capacity += (*pos == ',');

	yb_od_vlog_module_t *parsed = NULL;
	int parsed_count = 0;
	if (modules != NULL) {
		parsed = calloc(capacity, sizeof(yb_od_vlog_module_t));
		if (parsed == NULL)
			return -1;
	}

	const char *entry = vmodule;
	while (*entry) {
		const char *entry_end = strchr(entry, ',');
		if (entry_end == NULL)
			entry_end = entry + strlen(entry);
		if (entry_end == entry) {
			entry = *entry_end ? entry_end + 1 : entry_end;
			continue;
		}

		const char *eq = memchr(entry, '=', entry_end - entry);
		if (eq == NULL || eq == entry)
			goto error;
		for (const char *pos = entry; pos < eq; pos++) {
			if (!isalnum((unsigned char)*pos) &&
			    strchr("_.-*?", *pos) == NULL)
				goto error;
		}

		if (entry_end - eq != 2 || !isdigit((unsigned char)eq[1]))
			goto error;
		int verbosity = eq[1] - '0';

		if (parsed != NULL) {
			parsed[parsed_count].pattern = strndup(entry, eq - entry);
			if (parsed[parsed_count].pattern == NULL)
				goto error;
			parsed[parsed_count].verbosity = verbosity;
			parsed_count++;
		}

		entry = *entry_end ? entry_end + 1 : entry_end;
	}

	if (modules != NULL) {
		*modules = parsed;
		*count = parsed_count;
	}
	return 0;

error:
	if (parsed != NULL)
		yb_od_vlog_modules_free(parsed, parsed_count);
	return -1;
}

int yb_od_vlog_validate_vmodule(const char *vmodule)
{
	return yb_od_vlog_parse_vmodule(vmodule, NULL, NULL);
}

int yb_od_vlog_configure(int verbosity, const char *vmodule)
{
	yb_od_vlog_module_t *modules;
	int count;
	if (yb_od_vlog_parse_vmodule(vmodule ? vmodule : "", &modules,
				     &count) == -1)
		return -1;

	pthread_mutex_lock(&yb_od_vlog_mu);
	yb_od_vlog_module_t *old_modules = yb_od_vlog_modules;
	int old_count = yb_od_vlog_modules_count;
	yb_od_vlog_modules = modules;
	yb_od_vlog_modules_count = count;
	yb_od_vlog_verbosity = verbosity;
	yb_od_vlog_epoch++;
	pthread_mutex_unlock(&yb_od_vlog_mu);

	yb_od_vlog_modules_free(old_modules, old_count);
	return 0;
}

static const char *yb_od_vlog_basename(const char *file)
{
	const char *slash = strrchr(file, '/');
	return slash ? slash + 1 : file;
}

int yb_od_vlog_site_resolve(yb_od_vlog_site_t *site)
{
	char module[128];
	od_snprintf(module, sizeof(module), "%s",
		    yb_od_vlog_basename(site->file));
	char *extension = strrchr(module, '.');
	if (extension != NULL)
		*extension = '\0';

	pthread_mutex_lock(&yb_od_vlog_mu);
	int verbosity = yb_od_vlog_verbosity;
	for (int i = 0; i < yb_od_vlog_modules_count; i++) {
		if (fnmatch(yb_od_vlog_modules[i].pattern, module, 0) == 0) {
			verbosity = yb_od_vlog_modules[i].verbosity;
			break;
		}
	}
	/*
	 * The epoch is stored last: a reader that sees the new epoch must also
	 * see the verbosity resolved for it.
	 */
	site->verbosity = verbosity;
	site->epoch = yb_od_vlog_epoch;
	pthread_mutex_unlock(&yb_od_vlog_mu);

	return verbosity;
}

void yb_od_vlog_write(od_logger_t *logger, const char *file, int line,
		      void *client, void *server, char *fmt, ...)
{
	char context[128];
	od_snprintf(context, sizeof(context), "%s:%d",
		    yb_od_vlog_basename(file), line);

	va_list args;
	va_start(args, fmt);
	od_logger_write(logger, YB_OD_VLOG, context, client, server, fmt, args);
	va_end(args);
}
