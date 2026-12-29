/*-------------------------------------------------------------------------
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
 *    src/backend/utils/misc/yb_pg_conf_validator.c
 *
 *
 * yb_pg_conf_validator.c
 *    Validate PostgreSQL configuration files without applying settings.
 *
 * This file implements yb_pg_validate_conf_file(), a SQL-callable function
 * that validates all three configuration files:
 *  - YB postgres conf file with GUCs (ysql_pg.conf)
 *  - HBA conf file ysql_hba.conf
 *  - Ident conf file ysql_ident.conf
 *
 *
 * This function is used for gflag validation of the corresponding gflags.
 *
 *-------------------------------------------------------------------------
 */

#include "postgres.h"

#include "access/htup_details.h"
#include "fmgr.h"
#include "funcapi.h"
#include "libpq/hba.h"
#include "miscadmin.h"
#include "utils/builtins.h"
#include "utils/elog.h"
#include "utils/guc.h"

PG_FUNCTION_INFO_V1(yb_pg_validate_conf_file);

/* Messages of the HBA or ident validation that is running */
static StringInfo captured_messages = NULL;
static emit_log_hook_type prev_emit_log_hook = NULL;

static char *validate_auth_file(const char *path, bool is_ident);
static char *yb_capture_error(MemoryContext oldcxt);

/*
 * yb_pg_validate_conf_file(hba_path text, guc_path text, ident_path text,
 *     OUT hba_error text, OUT guc_error text, OUT ident_error text)
 *
 * Validates all three configuration files. NULL path skips validation for
 * that conf file, however it is recommended to validate all confs together.
 * Validation errors from one file do not prevent validation of the others.
 * Each OUT parameter is NULL on success or contains the error message.
 *
 * Superuser-only for security (reads arbitrary file paths).
 */
Datum
yb_pg_validate_conf_file(PG_FUNCTION_ARGS)
{
	char	   *hba_path = PG_ARGISNULL(0) ? NULL
		: text_to_cstring(PG_GETARG_TEXT_PP(0));
	char	   *guc_path = PG_ARGISNULL(1) ? NULL
		: text_to_cstring(PG_GETARG_TEXT_PP(1));
	char	   *ident_path = PG_ARGISNULL(2) ? NULL
		: text_to_cstring(PG_GETARG_TEXT_PP(2));
	TupleDesc	tupdesc;
	Datum		values[3];
	bool		nulls[3] = {true, true, true};
	MemoryContext oldcxt;

	if (!superuser())
		ereport(ERROR,
				(errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
				 errmsg("must be superuser to validate configuration files")));

	if (get_call_result_type(fcinfo, NULL, &tupdesc) != TYPEFUNC_COMPOSITE)
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("function returning record called in context "
						"that cannot accept type record")));

	tupdesc = BlessTupleDesc(tupdesc);
	oldcxt = CurrentMemoryContext;

	/*
	 * Validate GUC config. Errors are reported via ereport ERROR.
	 */
	if (guc_path)
	{
		PG_TRY();
		{
			YbValidateConfigFile(guc_path);
		}
		PG_CATCH();
		{
			char	   *err = yb_capture_error(oldcxt);

			Assert(err != NULL);
			values[1] = CStringGetTextDatum(err);
			nulls[1] = false;
			pfree(err);
		}
		PG_END_TRY();
	}

	if (hba_path)
	{
		char	   *err = validate_auth_file(hba_path, false /* is_ident */ );

		if (err)
		{
			values[0] = CStringGetTextDatum(err);
			nulls[0] = false;
		}
	}

	if (ident_path)
	{
		char	   *err = validate_auth_file(ident_path, true /* is_ident */ );

		if (err)
		{
			values[2] = CStringGetTextDatum(err);
			nulls[2] = false;
		}
	}

	PG_RETURN_DATUM(HeapTupleGetDatum(heap_form_tuple(tupdesc, values, nulls)));
}

static void
append_message(StringInfo buf, const ErrorData *edata)
{
	if (buf->len > 0)
		appendStringInfoChar(buf, '\n');
	appendStringInfoString(buf, edata->message);
	if (edata->detail)
		appendStringInfo(buf, " (%s)", edata->detail);
	if (edata->hint)
		appendStringInfo(buf, " HINT: %s", edata->hint);
}

static void
capture_log_message(ErrorData *edata)
{
	if (edata->elevel == LOG)
	{
		append_message(captured_messages, edata);
		/* The caller of the SQL function gets it instead of the server log */
		edata->output_to_server = false;
	}

	if (prev_emit_log_hook)
		prev_emit_log_hook(edata);
}

/*
 * Validate an HBA or ident file. Returns NULL if it is valid, else the
 * messages of the parser.
 *
 * The result of load_hba/load_ident decides, not the messages: PostgreSQL also
 * logs messages about lines that it accepts, for example a hostssl line when
 * SSL is off. The parser sends its messages only to the log, and returning them
 * would need many changes to PG code, so take them from emit_log_hook.
 */
static char *
validate_auth_file(const char *path, bool is_ident)
{
	MemoryContext oldcxt = CurrentMemoryContext;
	StringInfo	messages = makeStringInfo();
	volatile bool ok = false;
	int			guc_nestlevel;

	/* emit_log_hook only sees the messages that log_min_messages lets through */
	guc_nestlevel = NewGUCNestLevel();
	(void) set_config_option("log_min_messages", "log", PGC_SUSET,
							 PGC_S_SESSION, GUC_ACTION_SAVE, true, 0, false);

	captured_messages = messages;
	prev_emit_log_hook = emit_log_hook;
	emit_log_hook = capture_log_message;

	PG_TRY();
	{
		ok = is_ident ? load_ident(CurrentMemoryContext, path) : load_hba(path);
	}
	PG_CATCH();
	{
		appendStringInfoString(messages, yb_capture_error(oldcxt));
	}
	PG_END_TRY();

	emit_log_hook = prev_emit_log_hook;
	captured_messages = NULL;
	AtEOXact_GUC(false, guc_nestlevel);

	if (ok)
		return NULL;
	if (messages->len == 0)
		appendStringInfo(messages, "%s configuration file \"%s\" contains errors",
						 is_ident ? "ident" : "HBA", path);
	return messages->data;
}

/*
 * Captures PG error information from within a PG_CATCH block.
 * Returns a palloc'd C string with the error message.
 */
static char *
yb_capture_error(MemoryContext oldcxt)
{
	ErrorData  *edata;
	StringInfoData buf;

	MemoryContextSwitchTo(oldcxt);
	edata = CopyErrorData();
	FlushErrorState();

	initStringInfo(&buf);
	append_message(&buf, edata);
	FreeErrorData(edata);

	return buf.data;
}
