/*--------------------------------------------------------------------------------------------------
 *
 * yb_osc_validate.c
 *    Checks that yb_begin_mirror_table runs before it starts an online schema
 *    change job.
 *
 * Copyright (c) YugabyteDB, Inc.
 *
 * Licensed under the Apache License, Version 2.0 (the "License"); you may not use this file
 * except in compliance with the License.  You may obtain a copy of the License at
 *
 * http://www.apache.org/licenses/LICENSE-2.0
 *
 * IDENTIFICATION
 *    src/backend/yb_online_schema_change/yb_osc_validate.c
 *--------------------------------------------------------------------------------------------------
 */
#include "postgres.h"

#include "access/genam.h"
#include "access/htup_details.h"
#include "access/sysattr.h"
#include "access/table.h"
#include "access/tableam.h"
#include "catalog/dependency.h"
#include "catalog/pg_attribute.h"
#include "catalog/pg_constraint.h"
#include "catalog/pg_inherits.h"
#include "catalog/pg_proc.h"
#include "catalog/pg_type.h"
#include "commands/proclang.h"
#include "executor/tuptable.h"
#include "miscadmin.h"
#include "pg_yb_utils.h"
#include "utils/acl.h"
#include "utils/builtins.h"
#include "utils/fmgroids.h"
#include "utils/guc.h"
#include "utils/lsyscache.h"
#include "utils/relcache.h"
#include "utils/rls.h"
#include "utils/snapmgr.h"
#include "utils/syscache.h"
#include "yb/yql/pggate/ybc_pggate.h"
#include "yb_osc_internal.h"


/*
 * The cutover swaps the table names, and a rename cannot move a relation to
 * another schema.
 */
static void
EnsureSameSchema(Relation srcRel, Relation dstRel)
{
	if (RelationGetNamespace(srcRel) != RelationGetNamespace(dstRel))
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
				 errmsg("source and target tables must be in the same schema")));
}

/*
 * pg_inherits names tables by OID, so the cutover rename would leave the
 * renamed table in the hierarchy while its replacement stands outside it.
 * DML addressed to an ancestor would also fire no statement trigger on rel,
 * and the copy would read an inheritance parent together with its children.
 */
static void
EnsureNotInHierarchy(Relation rel, bool isSource)
{
	const char *role = isSource ? "source" : "target";

	if (rel->rd_rel->relispartition)
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
				 errmsg("%s table \"%s\" is a partition", role,
						RelationGetRelationName(rel))));

	if (has_superclass(RelationGetRelid(rel)))
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("%s table \"%s\" inherits from another table", role,
						RelationGetRelationName(rel)),
				 errdetail("Online schema change of tables that use table inheritance is not supported.")));

	if (find_inheritance_children(RelationGetRelid(rel), NoLock) != NIL)
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("%s table \"%s\" has inheritance children", role,
						RelationGetRelationName(rel)),
				 errdetail("Online schema change of tables that use table inheritance is not supported.")));
}

/*
 * Require a key witness: a unique index on the source whose key columns are a
 * subset of the target's primary key, or one on the target that covers the
 * source's primary key.  Distinct source rows must reach distinct target keys:
 * the copy writes the target's rows blindly, so two source rows with the same
 * target key would collapse into one, and a DELETE of either would tombstone
 * the row that stands for the other.  See YbOscGetKeyWitnessAttnums.
 *
 * The two primary keys need not match, and the sharding schemes may differ.
 */
static void
ValidateKeyWitness(Relation srcRel, Relation dstRel)
{
	(void) YbOscGetKeyWitnessAttnums(srcRel, dstRel);
}

/*
 * Check that the transform is a PL/pgSQL function from the source row type
 * to the target row type.
 */
static YbOscTransform *
ValidateTransformFn(Oid transformFnOid, Relation srcRel, Relation dstRel)
{
	HeapTuple	proctup = SearchSysCache1(PROCOID, ObjectIdGetDatum(transformFnOid));

	if (!HeapTupleIsValid(proctup))
		ereport(ERROR,
				(errcode(ERRCODE_UNDEFINED_FUNCTION),
				 errmsg("transform function with OID %u does not exist", transformFnOid)));

	Form_pg_proc procform = (Form_pg_proc) GETSTRUCT(proctup);

	if (procform->prolang != get_language_oid("plpgsql", false /* missing_ok */ ))
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
				 errmsg("transform function \"%s\" must be a PL/pgSQL function",
						NameStr(procform->proname)),
				 errhint("Declare it with LANGUAGE plpgsql.")));

	if (procform->pronargs != 1)
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
				 errmsg("transform function must take exactly one argument")));

	Oid			srcType = srcRel->rd_rel->reltype;
	Oid			dstType = dstRel->rd_rel->reltype;
	Oid			argType = procform->proargtypes.values[0];

	if (argType != srcType)
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
				 errmsg("transform function argument type must be \"%s\"",
						RelationGetRelationName(srcRel))));

	if (procform->prorettype != dstType)
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
				 errmsg("transform function return type must be \"%s\"",
						RelationGetRelationName(dstRel))));

	ReleaseSysCache(proctup);

	return YbOscCompileTransform(transformFnOid, srcRel, dstRel);
}

/*
 * The target must have no foreign keys while the copy runs.  An RI check on
 * the copy's INSERT ... SELECT would run a nested statement, which
 * ybOscRejectNestedTableAccess rejects, and the parent-side actions of a
 * foreign key would change the target outside the capture trigger.
 */
static void
EnsureDstNoForeignKeys(Relation dstRel)
{
	if (RelationGetFKeyList(dstRel) != NIL)
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("target table \"%s\" of an online schema change must not have foreign keys",
						RelationGetRelationName(dstRel)),
				 errhint("Add them after the online schema change finishes.")));
}

/*
 * Reject a stored generated column or an identity column on the target.  The
 * trigger writes rows through YbExecInsertRow, which does not compute
 * generated columns.  The copy's INSERT ... SELECT names every column, which
 * the rewriter rejects for generated and GENERATED ALWAYS identity columns
 * (rewriteTargetListIU), but only once the copy runs, possibly hours into the
 * job.  A GENERATED BY DEFAULT identity column is rejected too, for the reason
 * given at EnsureDstNoOwnedSequences.
 */
static void
EnsureDstNoGeneratedColumns(Relation dstRel)
{
	TupleDesc	dstDesc = RelationGetDescr(dstRel);

	for (int i = 0; i < dstDesc->natts; i++)
	{
		Form_pg_attribute att = TupleDescAttr(dstDesc, i);

		if (att->attisdropped)
			continue;

		if (att->attgenerated)
			ereport(ERROR,
					(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
					 errmsg("target table \"%s\" of an online schema change must not have generated columns",
							RelationGetRelationName(dstRel)),
					 errdetail("Column \"%s\" is a generated column.",
							   NameStr(att->attname))));

		if (att->attidentity)
			ereport(ERROR,
					(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
					 errmsg("target table \"%s\" of an online schema change must not have identity columns",
							RelationGetRelationName(dstRel)),
					 errdetail("Column \"%s\" is an identity column.",
							   NameStr(att->attname)),
					 errhint("Give the column a DEFAULT that calls nextval() on the "
							 "source table's sequence instead.")));
	}
}

/*
 * Reject a target that owns a sequence, such as a serial column's.  The copy
 * and the trigger write explicit values and never advance it, so after cutover
 * its next value would repeat a key that is already in the table.
 */
static void
EnsureDstNoOwnedSequences(Relation dstRel)
{
	List	   *seqs = getOwnedSequences(RelationGetRelid(dstRel));

	if (seqs != NIL)
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("target table \"%s\" of an online schema change must not own a sequence",
						RelationGetRelationName(dstRel)),
				 errdetail("Sequence \"%s\" is owned by the target table.",
						   get_rel_name(linitial_oid(seqs))),
				 errhint("Give the column a DEFAULT that calls nextval() on the "
						 "source table's sequence instead.")));
}

/*
 * Reject a source that is referenced by a foreign key, including a
 * self-reference.  The constraint refers to the source by OID, so after
 * cutover it would still enforce against the old source.
 */
static void
EnsureSrcNoIncomingForeignKeys(Relation srcRel)
{
	ScanKeyData key[2];

	ScanKeyInit(&key[0], Anum_pg_constraint_confrelid, BTEqualStrategyNumber,
				F_OIDEQ, ObjectIdGetDatum(RelationGetRelid(srcRel)));
	ScanKeyInit(&key[1], Anum_pg_constraint_contype, BTEqualStrategyNumber,
				F_CHAREQ, CharGetDatum(CONSTRAINT_FOREIGN));

	Relation	pgConstraint = table_open(ConstraintRelationId, AccessShareLock);

	/* No index on confrelid; this runs once per job, so a seqscan is fine. */
	SysScanDesc scan = systable_beginscan(pgConstraint, InvalidOid /* no index */ ,
										  false /* indexOK */ , NULL /* snapshot */ ,
										  2 /* nkeys */ , key);
	HeapTuple	tuple = systable_getnext(scan);

	if (HeapTupleIsValid(tuple))
	{
		Form_pg_constraint con = (Form_pg_constraint) GETSTRUCT(tuple);
		char	   *conname = pstrdup(NameStr(con->conname));
		char	   *referencing = get_rel_name(con->conrelid);

		systable_endscan(scan);
		table_close(pgConstraint, AccessShareLock);

		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("source table \"%s\" of an online schema change must not be referenced by foreign keys",
						RelationGetRelationName(srcRel)),
				 errdetail("Constraint \"%s\" on table \"%s\" references it.",
						   conname, referencing ? referencing : "?")));
	}

	systable_endscan(scan);
	table_close(pgConstraint, AccessShareLock);
}

/*
 * Reject a source with foreign keys.  A foreign key stays with its table when
 * the cutover renames it, so the table that takes the source's name would not
 * enforce it.  Also checked at the cutover, since nothing blocks DDL on the
 * source while the job runs.
 */
void
YbOscEnsureSrcNoForeignKeys(Relation srcRel)
{
	if (RelationGetFKeyList(srcRel) != NIL)
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("source table \"%s\" of an online schema change must not have foreign keys",
						RelationGetRelationName(srcRel))));
}

/*
 * The copy reads the source and writes the target as the owner of the
 * transform, with row_security off (see yb_backfill_online_schema_change_chunk).
 * The caller must have that owner's privileges, so that the job cannot run
 * code with privileges the caller lacks, and the owner must be allowed to read
 * and write the tables, and not be subject to their row-level security, which
 * would fail every chunk.  Checked here so that the job fails before it starts
 * rather than on its first chunk.
 */
static void
EnsureTransformOwnerCanCopy(Oid transformFnOid, Relation srcRel, Relation dstRel)
{
	Oid			owner = YbOscTransformOwner(transformFnOid);
	char	   *fnName = get_func_name(transformFnOid);

	if (!has_privs_of_role(GetUserId(), owner))
		ereport(ERROR,
				(errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
				 errmsg("must be owner of transform function %s", fnName),
				 errdetail("The copy runs the transform with the privileges of its owner.")));

	if (pg_class_aclcheck(RelationGetRelid(srcRel), owner, ACL_SELECT) != ACLCHECK_OK)
		ereport(ERROR,
				(errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
				 errmsg("owner of transform function %s cannot read table \"%s\"",
						fnName, RelationGetRelationName(srcRel)),
				 errdetail("The copy reads the source as the owner of the transform."),
				 errhint("Grant SELECT on table \"%s\" to role \"%s\".",
						 RelationGetRelationName(srcRel),
						 GetUserNameFromId(owner, false))));

	if (pg_class_aclcheck(RelationGetRelid(dstRel), owner,
						  ACL_INSERT) != ACLCHECK_OK)
		ereport(ERROR,
				(errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
				 errmsg("owner of transform function %s cannot insert into target table \"%s\"",
						fnName, RelationGetRelationName(dstRel)),
				 errdetail("The copy writes the target as the owner of the transform."),
				 errhint("Grant INSERT on table \"%s\" to role \"%s\".",
						 RelationGetRelationName(dstRel),
						 GetUserNameFromId(owner, false))));

	for (int i = 0; i < 2; i++)
	{
		Relation	rel = i == 0 ? srcRel : dstRel;

		if (check_enable_rls(RelationGetRelid(rel), owner, true) == RLS_ENABLED)
			ereport(ERROR,
					(errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
					 errmsg("row-level security on table \"%s\" applies to the owner of transform function %s",
							RelationGetRelationName(rel), fnName),
					 errdetail("The copy runs as the owner of the transform, with row_security off."),
					 errhint("Make role \"%s\" the owner of table \"%s\", grant it BYPASSRLS, or disable row-level security on the table.",
							 GetUserNameFromId(owner, false),
							 RelationGetRelationName(rel))));
	}
}

/*
 * The copy writes blindly and nothing deletes from the target, so a row that
 * is already there and has no counterpart in the source would survive the
 * cutover as live data.  yb_begin_mirror_table holds ExclusiveLock on the
 * target, so no row can arrive between this probe and the start of the job.
 */
static void
EnsureTargetEmpty(Relation dstRel)
{
	TableScanDesc scan = table_beginscan(dstRel, GetActiveSnapshot(), 0, NULL);
	TupleTableSlot *slot = table_slot_create(dstRel, NULL);
	bool		hasRow = table_scan_getnextslot(scan, ForwardScanDirection, slot);

	ExecDropSingleTupleTableSlot(slot);
	table_endscan(scan);

	/*
	 * The scan cached the target's DocDB schema, whose version the backfill's
	 * delete-marker pin is about to bump.  A trigger write through the stale
	 * entry would fail with a schema version mismatch.
	 */
	YBCPgAlterTableInvalidateTableByOid(YBCGetDatabaseOid(dstRel),
										YbGetRelfileNodeId(dstRel));

	if (hasRow)
		ereport(ERROR,
				(errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
				 errmsg("target table \"%s\" is not empty",
						RelationGetRelationName(dstRel)),
				 errdetail("Rows already in the target would survive the cutover."),
				 errhint("Truncate the target table first.")));
}

void
YbOscValidate(Relation srcRel, Relation dstRel, Oid transformFnOid)
{
	EnsureSameSchema(srcRel, dstRel);
	EnsureNotInHierarchy(srcRel, true /* isSource */ );
	EnsureNotInHierarchy(dstRel, false /* isSource */ );
	ValidateKeyWitness(srcRel, dstRel);

	(void) ValidateTransformFn(transformFnOid, srcRel, dstRel);
	EnsureDstNoForeignKeys(dstRel);
	EnsureDstNoGeneratedColumns(dstRel);
	EnsureDstNoOwnedSequences(dstRel);
	EnsureSrcNoIncomingForeignKeys(srcRel);
	YbOscEnsureSrcNoForeignKeys(srcRel);
	EnsureTransformOwnerCanCopy(transformFnOid, srcRel, dstRel);
	EnsureTargetEmpty(dstRel);
}
