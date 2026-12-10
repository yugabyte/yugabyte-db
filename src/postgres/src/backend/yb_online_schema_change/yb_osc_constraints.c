/*--------------------------------------------------------------------------------------------------
 *
 * yb_osc_constraints.c
 *    Carrying the source table's foreign keys over to the target.
 *
 *    The target has no foreign keys while the copy runs.  An RI check on the
 *    copy's INSERT ... SELECT would run a nested statement, which
 *    ybOscRejectNestedTableAccess rejects.  The parent-side actions of a
 *    foreign key would also change the target outside the capture trigger,
 *    whose tombstones are what keep a row that the copy has not reached yet
 *    from reappearing.
 *
 *    So the source enforces its foreign keys during the copy, and the
 *    resulting writes reach the target through the trigger.  At cutover each
 *    is recreated on the target without a validation scan, valid if it is
 *    valid on the source, and dropped from the source.
 *
 *    Skipping the scan is sound.  At cutover the target holds exactly
 *    transform(r) for each source row r.  The transform passes every
 *    foreign-key column through unchanged, with the same type, length and
 *    collation (YbOscCheckTransformBody, EnsureForeignKeyColumnsOnTarget), so
 *    the key compares the same on both tables.  The referenced tables are
 *    locked from before the cutover reads the source's keys until it commits.
 *    So a key that holds for every source row holds for every target row.
 *
 * Copyright (c) YugabyteDB, Inc.
 *
 * Licensed under the Apache License, Version 2.0 (the "License"); you may not use this file
 * except in compliance with the License.  You may obtain a copy of the License at
 *
 * http://www.apache.org/licenses/LICENSE-2.0
 *
 * IDENTIFICATION
 *    src/backend/yb_online_schema_change/yb_osc_constraints.c
 *--------------------------------------------------------------------------------------------------
 */
#include "postgres.h"

#include "access/xact.h"
#include "executor/spi.h"
#include "nodes/parsenodes.h"
#include "parser/parser.h"
#include "storage/lmgr.h"
#include "tcop/dest.h"
#include "tcop/utility.h"
#include "utils/builtins.h"
#include "utils/lsyscache.h"
#include "utils/rel.h"
#include "yb_osc_internal.h"


typedef struct YbOscForeignKey
{
	char	   *conname;
	char	   *condef;			/* pg_get_constraintdef() output */
	bool		convalidated;
	Oid			confrelid;
} YbOscForeignKey;


/*
 * Read the foreign keys of relOid.  pg_get_constraintdef refers to columns by
 * name, so its output also applies to a target whose column order differs.
 *
 * A foreign key that references a partitioned table also has a derived
 * constraint for each referenced partition (conparentid set), which adding or
 * dropping the key itself handles.  Those are left out unless withDerived.
 */
static List *
CollectForeignKeys(Oid relOid, bool withDerived)
{
	List	   *result = NIL;
	MemoryContext callerCtx = CurrentMemoryContext;

	if (SPI_connect() != SPI_OK_CONNECT)
		ereport(ERROR, (errmsg("SPI_connect failed")));

	const char *sql =
		"SELECT conname, pg_catalog.pg_get_constraintdef(oid), convalidated, confrelid "
		"FROM pg_catalog.pg_constraint "
		"WHERE conrelid = $1 AND contype = 'f' AND ($2 OR conparentid = 0) "
		"ORDER BY conname";

	Oid			argtypes[2] = {OIDOID, BOOLOID};
	Datum		values[2] = {ObjectIdGetDatum(relOid), BoolGetDatum(withDerived)};

	if (SPI_execute_with_args(sql, 2, argtypes, values, NULL, true, 0) != SPI_OK_SELECT)
		ereport(ERROR, (errmsg("failed to query foreign keys of relation %u", relOid)));

	for (uint64 i = 0; i < SPI_processed; i++)
	{
		HeapTuple	tuple = SPI_tuptable->vals[i];
		TupleDesc	tupdesc = SPI_tuptable->tupdesc;
		bool		isnull = false;

		Datum		nameDatum = SPI_getbinval(tuple, tupdesc, 1, &isnull);
		Datum		defDatum = SPI_getbinval(tuple, tupdesc, 2, &isnull);
		Datum		validDatum = SPI_getbinval(tuple, tupdesc, 3, &isnull);
		Datum		confrelidDatum = SPI_getbinval(tuple, tupdesc, 4, &isnull);

		MemoryContext oldctx = MemoryContextSwitchTo(callerCtx);
		YbOscForeignKey *fk = palloc(sizeof(YbOscForeignKey));

		fk->conname = pstrdup(NameStr(*DatumGetName(nameDatum)));
		fk->condef = TextDatumGetCString(defDatum);
		fk->convalidated = DatumGetBool(validDatum);
		fk->confrelid = DatumGetObjectId(confrelidDatum);
		result = lappend(result, fk);
		MemoryContextSwitchTo(oldctx);
	}

	SPI_finish();

	return result;
}

static char *
QuoteQualifiedRelNameByOid(Oid relOid)
{
	return quote_qualified_identifier(get_namespace_name(get_rel_namespace(relOid)),
									  get_rel_name(relOid));
}

static void
ExecAlterTable(const char *sql)
{
	if (SPI_connect() != SPI_OK_CONNECT)
		ereport(ERROR, (errmsg("SPI_connect failed")));

	if (SPI_execute(sql, false, 0) != SPI_OK_UTILITY)
		ereport(ERROR, (errmsg("online schema change constraint DDL failed: %s", sql)));

	SPI_finish();
}

/*
 * Lock every table that a foreign key of srcOid references, partitions
 * included, in OID order, as strongly as the cutover will: dropping the
 * source's foreign key takes AccessExclusiveLock on each, as
 * RemoveTriggerById does.
 * Called before the cutover locks the source and the target.  A write to a
 * referenced table whose cascading action writes the source locks the two in
 * that order, so locking the referenced table only after the source could
 * deadlock with it.
 *
 * The foreign keys are read now, not taken from begin: with object locking off
 * nothing keeps them from changing while the job runs.  A key added between
 * here and the cutover's locks is still carried over correctly; only the
 * deadlock avoidance misses its table.
 */
void
YbOscLockForeignKeyReferencedTables(Oid srcOid)
{
	List	   *relids = NIL;
	ListCell   *lc;

	foreach(lc, CollectForeignKeys(srcOid, true /* withDerived */ ))
		relids = list_append_unique_oid(relids, ((YbOscForeignKey *) lfirst(lc))->confrelid);
	list_sort(relids, list_oid_cmp);

	foreach(lc, relids)
		LockRelationOid(lfirst_oid(lc), AccessExclusiveLock);
}

/*
 * Recreate each foreign key of srcOid on dstOid, under the same name, without
 * a validation scan (see the file header for why that is sound).  A key that
 * is NOT VALID on the source stays NOT VALID.  On a partitioned target the
 * ALTER TABLE recurses to the partitions, also without a scan.
 */
void
YbOscCarryOverForeignKeys(Oid srcOid, Oid dstOid)
{
	char	   *dstQual = QuoteQualifiedRelNameByOid(dstOid);
	ListCell   *lc;

	foreach(lc, CollectForeignKeys(srcOid, false /* withDerived */ ))
	{
		YbOscForeignKey *fk = (YbOscForeignKey *) lfirst(lc);
		char	   *sql = psprintf("ALTER TABLE %s ADD CONSTRAINT %s %s",
								   dstQual, quote_identifier(fk->conname), fk->condef);
		RawStmt    *rawStmt = linitial_node(RawStmt, raw_parser(sql, RAW_PARSE_DEFAULT));
		AlterTableStmt *stmt = castNode(AlterTableStmt, rawStmt->stmt);
		AlterTableCmd *cmd = linitial_node(AlterTableCmd, stmt->cmds);
		Constraint *con = castNode(Constraint, cmd->def);
		PlannedStmt *pstmt = makeNode(PlannedStmt);

		Assert(list_length(stmt->cmds) == 1 && con->contype == CONSTR_FOREIGN);

		/*
		 * SQL has no way to say this: NOT VALID also leaves the key
		 * unvalidated.  DetachPartitionFinalize builds its keys the same way.
		 */
		con->skip_validation = true;
		con->initially_valid = fk->convalidated;

		pstmt->commandType = CMD_UTILITY;
		pstmt->canSetTag = false;
		pstmt->utilityStmt = (Node *) stmt;
		pstmt->stmt_location = rawStmt->stmt_location;
		pstmt->stmt_len = rawStmt->stmt_len;

		ProcessUtility(pstmt, sql, false /* readOnlyTree */ , PROCESS_UTILITY_QUERY,
					   NULL /* params */ , NULL /* queryEnv */ , None_Receiver,
					   NULL /* qc */ );
		CommandCounterIncrement();
	}
}

/*
 * Drop the foreign keys of relOid.  Used on the source at cutover: a foreign
 * key follows its table through a rename, so the old source would otherwise
 * keep restricting or cascading changes to the referenced tables.
 */
void
YbOscDropForeignKeys(Oid relOid)
{
	List	   *fkeys = CollectForeignKeys(relOid, false /* withDerived */ );
	char	   *relQual = QuoteQualifiedRelNameByOid(relOid);
	ListCell   *lc;

	foreach(lc, fkeys)
	{
		YbOscForeignKey *fk = (YbOscForeignKey *) lfirst(lc);

		ExecAlterTable(psprintf("ALTER TABLE %s DROP CONSTRAINT %s",
								relQual, quote_identifier(fk->conname)));
	}
}
