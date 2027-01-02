/*--------------------------------------------------------------------------------------------------
 *
 * ybModifyTable.c
 *        YB routines to stmt_handle ModifyTable nodes.
 *
 * Copyright (c) YugabyteDB, Inc.
 *
 * Licensed under the Apache License, Version 2.0 (the "License"); you may not use this file except
 * in compliance with the License.  You may obtain a copy of the License at
 *
 * http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software distributed under the License
 * is distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express
 * or implied.  See the License for the specific language governing permissions and limitations
 * under the License.
 *
 * IDENTIFICATION
 *        src/backend/executor/ybModifyTable.c
 *
 *--------------------------------------------------------------------------------------------------
 */

#include "postgres.h"

#include <execinfo.h>

#include "access/htup_details.h"
#include "access/sysattr.h"
#include "access/xact.h"
#include "access/yb_scan_plan.h"
#include "access/yb_target.h"
#include "catalog/catalog.h"
#include "catalog/heap.h"
#include "catalog/indexing.h"
#include "catalog/pg_am_d.h"
#include "catalog/pg_attribute.h"
#include "catalog/pg_auth_members_d.h"
#include "catalog/pg_authid_d.h"
#include "catalog/pg_database.h"
#include "catalog/pg_db_role_setting_d.h"
#include "catalog/pg_namespace.h"
#include "catalog/pg_parameter_acl_d.h"
#include "catalog/pg_replication_origin_d.h"
#include "catalog/pg_shseclabel_d.h"
#include "catalog/pg_subscription_d.h"
#include "catalog/pg_tablespace_d.h"
#include "catalog/pg_trigger.h"
#include "catalog/pg_type.h"
#include "catalog/pg_yb_role_profile.h"
#include "catalog/pg_yb_role_profile_d.h"
#include "catalog/yb_catalog_version.h"
#include "catalog/yb_type.h"
#include "commands/dbcommands.h"
#include "commands/trigger.h"
#include "commands/yb_profile.h"
#include "executor/executor.h"
#include "executor/tuptable.h"
#include "executor/ybExpr.h"
#include "executor/ybModifyTable.h"
#include "executor/ybOptimizeModifyTable.h"
#include "miscadmin.h"
#include "nodes/execnodes.h"
#include "nodes/nodeFuncs.h"
#include "optimizer/optimizer.h"
#include "optimizer/ybplan.h"
#include "pg_yb_utils.h"
#include "tcop/pquery.h"
#include "utils/builtins.h"
#include "utils/catcache.h"
#include "utils/inval.h"
#include "utils/lsyscache.h"
#include "utils/rel.h"
#include "utils/relcache.h"
#include "utils/syscache.h"
#include "yb/yql/pggate/ybc_gflags.h"

bool		yb_disable_transactional_writes = false;
bool		yb_enable_upsert_mode = false;
bool		yb_fast_path_for_colocated_copy = false;

/*
 * Hack to ensure that the next CommandCounterIncrement() will call
 * CommandEndInvalidationMessages(). The result of this call is not
 * needed on the yb side, however the side effects are.
 */
void
MarkCurrentCommandUsed()
{
	(void) GetCurrentCommandId(true);
}

/*
 * Returns whether relation is capable of single row execution.
 */
bool
YBCIsSingleRowTxnCapableRel(ResultRelInfo *resultRelInfo)
{
	bool		has_triggers = resultRelInfo->ri_TrigDesc && resultRelInfo->ri_TrigDesc->numtriggers > 0;

	/*
	 * It would be nice to use YBCRelInfoHasSecondaryIndices(resultRelInfo)
	 * instead of the below, but that doesn't work because the callers (2 of 2
	 * at the time of writing) do not have that information populated yet.
	 */
	bool		has_indices = YBRelHasSecondaryIndices(resultRelInfo->ri_RelationDesc);

	return !has_indices && !has_triggers;
}

/*
 * Returns whether the planned statement may use the single-shard transaction
 * fast path.
 */
bool
YbIsSingleRowModifyTxnPlanned(PlannedStmt *pstmt, EState *estate)
{
	if (!IsYugaByteEnabled() || YbIsBatchedExecution() || IsTransactionBlock())
		return false;

	Assert(ActivePortal);

	if (ActivePortal->stmts->length != 1 || !YBCIsSingleRowModify(pstmt))
		return false;

	ResultRelInfo *resultRelInfo =
		(ResultRelInfo *) linitial(estate->es_opened_result_relations);

	/*
	 * For a single-row UPDATE, the planner skips scanning the row in a few
	 * cases, including statement-level UPDATE triggers without transition
	 * tables.  With such triggers, the UPDATE must not use the single-shard
	 * path, which commits the write on its own: the write has to commit or
	 * roll back with the triggers.  A partitioned table's statement triggers
	 * are on the root, the first opened result relation.
	 */
	if (pstmt->commandType == CMD_UPDATE)
	{
		TriggerDesc *trigdesc = resultRelInfo->ri_TrigDesc;

		return !(trigdesc && (trigdesc->trig_update_before_statement ||
							  trigdesc->trig_update_after_statement));
	}

	if (!YBCIsSingleRowTxnCapableRel(resultRelInfo))
		return false;

	/*
	 * The single-shard fast path requires the modification to be performed by
	 * one write request.  Without IOC pushdown, ON CONFLICT performs a separate
	 * conflict read, so it must use a distributed transaction instead.
	 */
	if (castNode(ModifyTable, pstmt->planTree)->onConflictAction != ONCONFLICT_NONE &&
		!resultRelInfo->ri_ybUseIocPushdown)
		return false;

	return true;
}

/*
 * Get the ybctid from a YB scan slot for UPDATE/DELETE.
 */
Datum
YBCGetYBTupleIdFromSlot(TupleTableSlot *slot)
{
	/*
	 * Look for ybctid in the slot's item pointer field first.
	 * Otherwise, look for it in the attribute list as a junk attribute.
	 */
	if (TABLETUPLE_YBCTID(slot) != 0)
	{
		return TABLETUPLE_YBCTID(slot);
	}

	for (int idx = 0; idx < slot->tts_nvalid; idx++)
	{
		Form_pg_attribute att = TupleDescAttr(slot->tts_tupleDescriptor, idx);

		if (strcmp(NameStr(att->attname), "ybctid") == 0 && !slot->tts_isnull[idx])
		{
			Assert(att->atttypid == BYTEAOID);
			return slot->tts_values[idx];
		}
	}

	return 0;
}

/*
 * Get the ybctid from a tuple.
 *
 * Note that if the relation has a DocDB RowId attribute, this will generate a new RowId value
 * meaning the ybctid will be unique. Therefore you should only use this if the relation has
 * a primary key or you're doing an insert.
 *
 * Return 0 if a key value of a single row UPDATE or DELETE doesn't fit in its
 * column's type: it matches no row, so the caller skips the write.
 */
Datum
YBCComputeYBTupleIdFromSlot(Relation rel, TupleTableSlot *slot)
{
	Oid			dboid = YBCGetDatabaseOid(rel);
	YbcPgTableDesc ybc_table_desc = NULL;

	HandleYBStatus(YBCPgGetTableDesc(dboid, YbGetRelfileNodeId(rel), &ybc_table_desc));
	Bitmapset  *pkey = YBGetTableFullPrimaryKeyBms(rel);
	AttrNumber	minattr = YBSystemFirstLowInvalidAttributeNumber + 1;
	YbcPgYBTupleIdDescriptor *descr = YBCCreateYBTupleIdDescriptor(dboid,
																   YbGetRelfileNodeId(rel),
																   bms_num_members(pkey));
	YbcPgAttrValueDescriptor *next_attr = descr->attrs;
	int			col = -1;

	while ((col = bms_next_member(pkey, col)) >= 0)
	{
		AttrNumber	attnum = col + minattr;

		next_attr->attr_num = attnum;
		/*
		 * Don't need to fill in for the DocDB RowId column, however we still
		 * need to add the column to the statement to construct the ybctid.
		 */
		if (attnum > 0)
		{
			Oid			type_id = TupleDescAttr(slot->tts_tupleDescriptor,
												attnum - 1)->atttypid;
			Oid			col_type_id = TupleDescAttr(RelationGetDescr(rel),
													attnum - 1)->atttypid;

			next_attr->datum = slot_getattr(slot, attnum, &next_attr->is_null);

			/*
			 * A key value of a single row UPDATE or DELETE can be an integer
			 * of another width than its column (yb_single_row_key_value in
			 * createplan.c):
			 * (1) If the column's type can hold it, bind it with the column's
			 *     type, as YbBindColumn does for scan keys: an integer has the
			 *     same Datum at every width.
			 * (2) Otherwise, it matches no row: return 0.
			 * The planner checks YbIsScanCompatible too, but a value of another
			 * type can still get here, such as through an expression index.
			 */
			if (type_id != col_type_id &&
				YbIsScanCompatible(getBaseType(col_type_id), type_id,
								   false /* is_value_scalar */ , (Datum) 0))
			{
				if (!next_attr->is_null &&
					YbIsValueOutOfRange(getBaseType(col_type_id), type_id,
										next_attr->datum))
				{
					pfree(descr);
					return (Datum) 0;
				}
				type_id = col_type_id;
			}

			next_attr->type_entity = YbDataTypeFromOidMod(attnum, type_id);
			next_attr->collation_id = ybc_get_attcollation(RelationGetDescr(rel), attnum);
		}
		else if (attnum == YBRowIdAttributeNumber)
		{
			next_attr->datum = 0;
			next_attr->is_null = false;
			next_attr->type_entity = NULL;
			next_attr->collation_id = InvalidOid;
		}
		else
		{
			Oid			type_id = SystemAttributeDefinition(attnum)->atttypid;

			next_attr->type_entity = YbDataTypeFromOidMod(attnum, type_id);
			next_attr->collation_id = ybc_get_attcollation(RelationGetDescr(rel), attnum);
			next_attr->datum = slot_getsysattr(slot, attnum, &next_attr->is_null);
		}
		YbcPgColumnInfo column_info = {0};

		HandleYBTableDescStatus(YBCPgGetColumnInfo(ybc_table_desc,
												   attnum,
												   &column_info), ybc_table_desc);
		YBSetupAttrCollationInfo(next_attr, &column_info);
		++next_attr;
	}
	uint64_t	tuple_id = 0;

	HandleYBStatus(YBCPgBuildYBTupleId(descr, &tuple_id));
	pfree(descr);
	return (Datum) tuple_id;
}

/*
 * Bind ybctid to the statement.
 */
static void
YBCBindTupleId(YbcPgStatement pg_stmt, Datum tuple_id)
{
	YbcPgExpr	ybc_expr = YBCNewConstant(pg_stmt, BYTEAOID, InvalidOid, tuple_id,
										  false /* is_null */ );

	HandleYBStatus(YBCPgDmlBindColumn(pg_stmt, YBTupleIdAttributeNumber, ybc_expr));
}

/*
 * Utility method to execute a prepared write statement.
 * Will handle the case if the write changes the system catalogs meaning
 * we need to increment the catalog versions accordingly.
 */
static void
YBCExecWriteStmt(YbcPgStatement ybc_stmt,
				 Relation rel,
				 int *rows_affected_count)
{
	YbSetCatalogCacheVersion(ybc_stmt, YbGetCatalogCacheVersion());

	bool		is_syscatalog_version_inc = YbMarkStatementIfCatalogVersionIncrement(ybc_stmt, rel);

	/* Execute the insert. */
	HandleYBStatus(YBCPgDmlExecWriteOp(ybc_stmt, rows_affected_count));

	/*
	 * Optimization to increment the catalog version for the local cache as
	 * this backend is already aware of this change and should update its
	 * catalog caches accordingly (without needing to ask the master).
	 * Note that, since the master catalog version should have been identically
	 * incremented, it will continue to match with the local cache version if
	 * and only if no other master changes occurred in the meantime (i.e. from
	 * other backends).
	 * If changes occurred, then a cache refresh will be needed as usual.
	 */
	if (is_syscatalog_version_inc)
	{
		/* TODO(shane) also update the shared memory catalog version here. */
		YbUpdateCatalogCacheVersion(YbGetCatalogCacheVersion() + 1);
	}

	if (YBIsDBCatalogVersionMode())
	{
		Oid			relid = RelationGetRelid(rel);

		if (RelationGetForm(rel)->relisshared &&
			(RelationSupportsSysCache(relid) ||
			 YbRelationIdIsInInitFileAndNotCached(relid) ||
			 YbSharedRelationIdNeedsGlobalImpact(relid)) &&
			!(*YBCGetGFlags()->ysql_disable_global_impact_ddl_statements))
		{
			/* NOTE: relisshared implies that rel is a system relation. */
			Assert(IsSystemRelation(rel));
			/*
			 * There are 3 sections in the next Assert. Relation ids
			 * in each section are grouped together and these sections
			 * are separated with an empty line.
			 *
			 * Section 1 contains relations in relcache init file that
			 * support sys cache. Should be kept in sync with shared
			 * relids in RelationSupportsSysCache.
			 *
			 * Section 2 contains relations in relcache init file but
			 * do not support sys cache. Should be kept in sync with
			 * YbRelationIdIsInInitFileAndNotCached.
			 *
			 * Section 3 contains relations that can be prefetched
			 * but do not have a PG catalog cache. Should be kept in
			 * sync with YbSharedRelationIdNeedsGlobalImpact.
			 */
			Assert(relid == AuthIdRelationId ||
				   relid == AuthIdRolnameIndexId ||
				   relid == AuthMemRelationId ||
				   relid == AuthMemRoleMemIndexId ||
				   relid == AuthMemMemRoleIndexId ||
				   relid == DatabaseRelationId ||
				   relid == TableSpaceRelationId ||
				   relid == ReplicationOriginRelationId ||
				   relid == ReplicationOriginIdentIndex ||
				   relid == ReplicationOriginNameIndex ||
				   relid == SubscriptionRelationId ||
				   relid == SubscriptionObjectIndexId ||
				   relid == SubscriptionNameIndexId ||
				   relid == ParameterAclRelationId ||
				   relid == ParameterAclParnameIndexId ||
				   relid == ParameterAclOidIndexId ||

				   relid == DatabaseNameIndexId ||
				   relid == SharedSecLabelRelationId ||
				   relid == SharedSecLabelObjectIndexId ||

				   relid == DbRoleSettingRelationId ||
				   relid == DbRoleSettingDatidRolidIndexId);

			YbSetIsGlobalDDL();
		}
	}
}

static void
YBCApplyInsertRow(YbcPgStatement insert_stmt,
				  Relation rel,
				  TupleTableSlot *slot,
				  OnConflictAction onConflictAction,
				  Datum *ybctid,
				  YbcPgTransactionSetting transaction_setting,
				  bool add_fk_reference_cache)
{
	Oid			relfileNodeId = YbGetRelfileNodeId(rel);
	AttrNumber	minattr = YBGetFirstLowInvalidAttributeNumber(rel);
	int			natts = RelationGetNumberOfAttributes(rel);
	Bitmapset  *pkey = YBGetTablePrimaryKeyBms(rel);
	TupleDesc	tupleDesc = RelationGetDescr(rel);

	/* Get the ybctid for the tuple and bind to statement */
	TABLETUPLE_YBCTID(slot) = ((ybctid != NULL && *ybctid != 0) ?
							   *ybctid :
							   YBCComputeYBTupleIdFromSlot(rel, slot));

	if (ybctid != NULL)
	{
		*ybctid = TABLETUPLE_YBCTID(slot);
	}
	int			buf_size = natts - minattr + 1;
	YbcBindColumn columns[buf_size];
	YbcBindColumn *column = columns;

	for (AttrNumber attnum = minattr; attnum <= natts; attnum++)
	{
		/* Skip virtual (system) and dropped columns */
		if (!IsRealYBColumn(rel, attnum) || bms_is_member(attnum - minattr, pkey))
		{
			continue;
		}

		column->attr_num = attnum;
		Oid			type_id = GetTypeId(attnum, tupleDesc);

		column->type_entity = YbDataTypeFromOidMod(InvalidAttrNumber, type_id);

		/*
		 * Postgres does not populate the column collation in tupleDesc but
		 * we must use the column collation in order to correctly compute the
		 * collation sortkey which later can be stored in DocDB. For example,
		 *   create table foo(id text collate "en-US-x-icu" primary key);
		 *   insert into foo values (1024);
		 *   insert into foo values ('2048' collate "C");
		 * Postgres will convert the integer 1024 to a text constant '1024'
		 * with the default collation. The text constant '2048' will retain
		 * its explicit collate "C". In both cases, in order to correctly
		 * compute collation sortkey, we must use the column collation
		 * "en-US-x-icu". When those two text constants are stored in the
		 * column, they will have the column collation when read out later.
		 * Postgres could have also converted both collations to the column
		 * collation but it appears that collation is not part of a type.
		 */
		Oid			collation_id = YBEncodingCollation(insert_stmt, attnum,
													   ybc_get_attcollation(RelationGetDescr(rel), attnum));

		column->datum = slot_getattr(slot, attnum, &column->is_null);
		YBGetCollationInfo(collation_id, column->type_entity, column->datum, column->is_null, &column->collation_info);

		/* Add the column value to the insert request */
		++column;
	}
	HandleYBStatus(YBCPgDmlBindRow(insert_stmt, TABLETUPLE_YBCTID(slot),
								   columns, column - columns));

	/*
	 * For system tables, mark tuple for invalidation from system caches
	 * at next command boundary.
	 *
	 * Do this now so if there is an error with insert we will re-query to get
	 * the correct state from the master.
	 */
	if (IsCatalogRelation(rel))
	{
		bool		shouldFree;
		HeapTuple	tuple = ExecFetchSlotHeapTuple(slot, false, &shouldFree);

		MarkCurrentCommandUsed();
		CacheInvalidateHeapTuple(rel, tuple, NULL);
		if (shouldFree)
			pfree(tuple);
	}

	if (onConflictAction == ONCONFLICT_YB_REPLACE)
	{
		HandleYBStatus(YBCPgInsertStmtSetUpsertMode(insert_stmt));
	}

	/*
	 * Add row into foreign key cache.
	 */
	if (add_fk_reference_cache && transaction_setting != YB_SINGLE_SHARD_TRANSACTION)
		YBCPgAddIntoForeignKeyReferenceCache(relfileNodeId,
											 TABLETUPLE_YBCTID(slot));

}

/*
 * Utility method to insert a tuple into the relation's backing YugaByte table.
 */
static void
YBCExecuteInsertInternal(Oid dboid,
						 Relation rel,
						 TupleTableSlot *slot,
						 OnConflictAction onConflictAction,
						 Datum *ybctid,
						 YbcPgTransactionSetting transaction_setting)
{
	uint64_t backfill_time = yb_backfill_timestamp;

	if (backfill_time != 0)
		transaction_setting = YB_NON_TRANSACTIONAL;

	YbcPgStatement insert_stmt = YbNewInsertForDb(dboid, rel, transaction_setting);

	YBCApplyInsertRow(insert_stmt, rel, slot, onConflictAction, ybctid,
					  transaction_setting, true /* add_fk_reference_cache */ );

	if (backfill_time != 0)
	{
		HandleYBStatus(YBCPgInsertStmtSetIsBackfill(insert_stmt,
													true /* is_backfill */ ));
		HandleYBStatus(YBCPgInsertStmtSetWriteTime(insert_stmt, backfill_time));
	}
	/* Execute the insert */
	YBCApplyWriteStmt(insert_stmt, rel);
}

static YbcPgOnConflictAction
YbToPgsqlOnConflictAction(OnConflictAction action)
{
	switch (action)
	{
		case ONCONFLICT_NONE:
			return YB_PG_ON_CONFLICT_NONE;
		case ONCONFLICT_NOTHING:
			return YB_PG_ON_CONFLICT_NOTHING;
		case ONCONFLICT_UPDATE:
			return YB_PG_ON_CONFLICT_UPDATE;
		default:
			break;
	}
	elog(ERROR, "Unexpected ON CONFLICT action for pushdown: %d", (int) action);
	pg_unreachable();
}

void
YBCExecuteInsert(Relation rel,
				 TupleTableSlot *slot,
				 OnConflictAction onConflictAction)
{
	YBCExecuteInsertForDb(YBCGetDatabaseOid(rel),
						  rel,
						  slot,
						  onConflictAction,
						  NULL /* ybctid */ ,
						  YB_TRANSACTIONAL);
}

void
YBCApplyWriteStmt(YbcPgStatement handle, Relation relation)
{
	/* Execute the insert */
	YBCExecWriteStmt(handle, relation, NULL /* rows_affected_count */ );

	/* Cleanup. */
	YBCPgDeleteStatement(handle);
}

static YbcPgTransactionSetting
YBCFixTransactionSetting(Relation rel,
						 YbcPgTransactionSetting transaction_setting)
{
	if ((transaction_setting == YB_TRANSACTIONAL) &&
		!IsSystemRelation(rel) && yb_disable_transactional_writes)
		return YB_NON_TRANSACTIONAL;
	return transaction_setting;
}

/*
 * Add the DO UPDATE SET values to the request.  We compute each value here
 * and send it as a constant, so DocDB does not evaluate any expression.  An
 * excluded value is read from the proposed row, so an expression in VALUES,
 * such as nextval(), is not evaluated a second time.
 */
static void
YbIocAssignConflictSet(YbcPgStatement stmt, Relation rel, ModifyTable *node,
					   TupleTableSlot *slot)
{
	TupleDesc desc = RelationGetDescr(rel);
	ListCell *lc_tle;
	ListCell *lc_col;

	Assert(list_length(node->onConflictSet) ==
		list_length(node->onConflictCols));

	forboth(lc_tle, node->onConflictSet, lc_col, node->onConflictCols)
	{
		TargetEntry *tle = lfirst_node(TargetEntry, lc_tle);
		Expr *expr = YbIocStripRelabel(tle->expr);
		AttrNumber attno = lfirst_int(lc_col);
		Form_pg_attribute attr = TupleDescAttr(desc, attno - 1);
		Datum value;
		bool isnull;
		Oid collation_id;

		if (IsA(expr, Const))
		{
			value = ((Const *) expr)->constvalue;
			isnull = ((Const *) expr)->constisnull;
		}
		else
		{
			/* set_plan_references made the excluded Var an INNER_VAR. */
			Var *var = castNode(Var, expr);
			Assert(var->varno == INNER_VAR && var->varattno > 0);
			value = slot_getattr(slot, var->varattno, &isnull);
		}

		/*
		 * YbIocDoUpdateCapableRel already falls back in this case.  We
		 * check it in release builds too, since DocDB does not enforce
		 * NOT NULL.  Nothing is written yet, so the error is safe.
		 */
		if (isnull && attr->attnotnull)
			elog(ERROR, "null value for NOT NULL column \"%s\" in pushed-down "
			"ON CONFLICT DO UPDATE", NameStr(attr->attname));

		/*
		 * Build the value with the target column's type, as
		 * YBCExecuteUpdate does.  With a RelabelType, the source column can
		 * have another type, such as int for an oid column.  pggate
		 * rejects a value whose storage type does not match the column.
		 */
		collation_id = YBEncodingCollation(stmt, attno, attr->attcollation);

		HandleYBStatus(YBCPgDmlAssignColumn(stmt, attno,
										YBCNewConstant(stmt,
													   attr->atttypid,
													   collation_id,
													   value, isnull)));
	}
}

/*
 * Ask DocDB to return every column of the updated row, except dropped ones.
 * This lets ExecProcessReturning evaluate any RETURNING list, including a
 * whole-row reference.  Asking for only the referenced columns would need an
 * expression walk, and that walk would have to stay in sync with everything
 * RETURNING can reference.
 */
static void
YbIocAppendReturningTargets(YbcPgStatement stmt, Relation rel)
{
	TupleDesc	desc = RelationGetDescr(rel);
	List	   *refs = NIL;

	for (int i = 0; i < desc->natts; i++)
	{
		Form_pg_attribute attr = TupleDescAttr(desc, i);
		YbExprColrefDesc *ref;

		if (attr->attisdropped)
			continue;

		ref = makeNode(YbExprColrefDesc);
		ref->attno = attr->attnum;
		ref->typid = attr->atttypid;
		ref->typmod = attr->atttypmod;
		ref->collid = attr->attcollation;
		refs = lappend(refs, ref);
	}

	YbDmlAppendTargets(refs, stmt);
}

/*
 * Fetch the updated row returned by DocDB into oc_ProjSlot.  This slot has
 * the table's row type, and the pushdown path does not use it for anything
 * else.  So the caller can run the regular ExecProcessReturning on it.
 */
static void
YbIocFetchUpdatedRow(YbcPgStatement stmt, ResultRelInfo *resultRelInfo,
					 Datum ybctid)
{
	TupleTableSlot *rslot = resultRelInfo->ri_onConflict->oc_ProjSlot;
	TupleDesc	desc = rslot->tts_tupleDescriptor;
	YbcPgSysColumns syscols;
	bool		has_data = false;

	ExecClearTuple(rslot);
	/* Fetch fills only the requested columns. */
	memset(rslot->tts_isnull, true, desc->natts * sizeof(bool));
	HandleYBStatus(YBCPgDmlFetch(stmt, desc->natts,
								 (uint64_t *) rslot->tts_values,
								 rslot->tts_isnull, &syscols, &has_data));
	if (!has_data)
		elog(ERROR, "no row returned for pushed-down ON CONFLICT DO UPDATE");
	ExecStoreVirtualTuple(rslot);
	rslot->tts_tableOid = RelationGetRelid(resultRelInfo->ri_RelationDesc);
	/*
	 * DocDB does not return ybctid, and slot_getsysattr reads RETURNING
	 * ybctid from the slot as not null.
	 */
	TABLETUPLE_YBCTID(rslot) = ybctid;
}

/*
 * Execute a single-row INSERT ... ON CONFLICT DO NOTHING or DO UPDATE with
 * conflict resolution pushed to DocDB.  Executes the op non-bufferably
 * (required to read the response synchronously).  Returns INSERTED if DocDB
 * inserted the row, SKIPPED if it skipped the row because of a conflict
 * (DO NOTHING), and UPDATED if it updated the conflicting row (DO UPDATE).
 *
 * For UPDATED, none of ExecUpdate runs.  This is safe because
 * YbIsIocPushdownCapableRel already rejected any relation where ExecUpdate
 * would do more than write the SET values.  With RETURNING, the updated row
 * is in oc_ProjSlot.
 */
YbcPgOnConflictOutcome
YBCExecuteIocPushdown(ResultRelInfo *resultRelInfo,
					  TupleTableSlot *slot,
					  EState *estate,
					  ModifyTable *node)
{
	Relation	rel = resultRelInfo->ri_RelationDesc;
	OnConflictAction onConflictAction = node->onConflictAction;
	bool		fetch_returning = (onConflictAction == ONCONFLICT_UPDATE &&
							resultRelInfo->ri_projectReturning != NULL);
	Oid			dboid = YBCGetDatabaseOid(rel);

	YbcPgTransactionSetting transaction_setting =
		estate->yb_es_is_single_row_modify_txn ?
		YB_SINGLE_SHARD_TRANSACTION :
		YB_TRANSACTIONAL;

	transaction_setting = YBCFixTransactionSetting(rel, transaction_setting);

	Assert(!YBRelHasSecondaryIndices(rel));
	Assert(onConflictAction == ONCONFLICT_NOTHING ||
		onConflictAction == ONCONFLICT_UPDATE);

	MemoryContext oldContext = MemoryContextSwitchTo(GetPerTupleMemoryContext(estate));
	YbcPgStatement insert_stmt = YbNewInsertForDb(dboid, rel, transaction_setting);
	int			rows_affected_count = 0;
	YbcPgOnConflictOutcome outcome = YB_PG_ON_CONFLICT_OUTCOME_UNKNOWN;


	YBCApplyInsertRow(insert_stmt, rel, slot, onConflictAction,
					  NULL /* ybctid */ , transaction_setting,
					  false /* add_fk_reference_cache */ );

	HandleYBStatus(YBCPgInsertStmtSetOnConflictAction(insert_stmt,
													  YbToPgsqlOnConflictAction(onConflictAction)));

	if (onConflictAction == ONCONFLICT_UPDATE)
		YbIocAssignConflictSet(insert_stmt, rel, node, slot);

	if (fetch_returning)
		YbIocAppendReturningTargets(insert_stmt, rel);

	/*
	 * Passing a non-NULL rows_affected_count forces the op non-bufferable
	 * (see PgApiImpl::DmlExecWriteOp), so the response is available here.
	 * DocDB reports 1 for an insert or an update, and 0 for a skipped
	 * duplicate.
	 */
	YBCExecWriteStmt(insert_stmt, rel, &rows_affected_count);
	HandleYBStatus(YBCPgDmlGetOnConflictOutcome(insert_stmt, &outcome));

	/*
	 * Fetch before deleting the statement, which holds the response.  The
	 * arbiter is the primary key, so the updated row has the ybctid the insert
	 * was bound to.
	 */
	if (outcome == YB_PG_ON_CONFLICT_OUTCOME_UPDATED && fetch_returning)
		YbIocFetchUpdatedRow(insert_stmt, resultRelInfo,
							 TABLETUPLE_YBCTID(slot));

	YBCPgDeleteStatement(insert_stmt);
	MemoryContextSwitchTo(oldContext);

	switch (outcome)
	{
		case YB_PG_ON_CONFLICT_OUTCOME_INSERTED:
			/*
			 * TODO: Add the row to the foreign key reference cache when tables
			 * referenced by foreign keys become eligible for pushdown.
			 */
			return YB_PG_ON_CONFLICT_OUTCOME_INSERTED;
		case YB_PG_ON_CONFLICT_OUTCOME_SKIPPED:
			return YB_PG_ON_CONFLICT_OUTCOME_SKIPPED;
		case YB_PG_ON_CONFLICT_OUTCOME_UPDATED:
			return YB_PG_ON_CONFLICT_OUTCOME_UPDATED;
		case YB_PG_ON_CONFLICT_OUTCOME_UNKNOWN:
			elog(ERROR, "no ON CONFLICT outcome in pushed-down insert response");
			break;
	}
	pg_unreachable();
}

void
YBCExecuteInsertHeapTupleForDb(Oid dboid,
							   Relation rel,
							   HeapTuple tuple,
							   OnConflictAction onConflictAction,
							   Datum *ybctid,
							   YbcPgTransactionSetting transaction_setting)
{
	TupleTableSlot *slot = MakeSingleTupleTableSlot(RelationGetDescr(rel),
													&TTSOpsHeapTuple);

	ExecStoreHeapTuple(tuple, slot, false);
	YBCExecuteInsertForDb(dboid, rel, slot, onConflictAction, ybctid,
						  transaction_setting);
	HEAPTUPLE_YBCTID(tuple) = TABLETUPLE_YBCTID(slot);
	ExecDropSingleTupleTableSlot(slot);
}

void
YBCExecuteInsertForDb(Oid dboid,
					  Relation rel,
					  TupleTableSlot *slot,
					  OnConflictAction onConflictAction,
					  Datum *ybctid,
					  YbcPgTransactionSetting transaction_setting)
{
	YBCExecuteInsertInternal(dboid,
							 rel,
							 slot,
							 onConflictAction,
							 ybctid,
							 YBCFixTransactionSetting(rel, transaction_setting));
}

void
YBCExecuteNonTxnInsert(Relation rel,
					   TupleTableSlot *slot,
					   OnConflictAction onConflictAction)
{
	YBCExecuteNonTxnInsertForDb(YBCGetDatabaseOid(rel),
								rel,
								slot,
								onConflictAction,
								NULL /* ybctid */ );
}

void
YBCExecuteNonTxnInsertForDb(Oid dboid,
							Relation rel,
							TupleTableSlot *slot,
							OnConflictAction onConflictAction,
							Datum *ybctid)
{
	YBCExecuteInsertInternal(dboid,
							 rel,
							 slot,
							 onConflictAction,
							 ybctid,
							 YB_NON_TRANSACTIONAL);
}

void
YBCHeapInsert(ResultRelInfo *resultRelInfo,
			  TupleTableSlot *slot,
			  YbcPgStatement blockInsertStmt,
			  EState *estate,
			  OnConflictAction onConflictAction)
{
	/*
	 * get information on the (current) result relation
	 */
	Relation	resultRelationDesc = resultRelInfo->ri_RelationDesc;

	slot->tts_tableOid = RelationGetRelid(resultRelationDesc);
	YbcPgTransactionSetting transaction_setting = (estate->yb_es_is_single_row_modify_txn ?
												   YB_SINGLE_SHARD_TRANSACTION :
												   YB_TRANSACTIONAL);

	if (blockInsertStmt)
	{
		YBCApplyInsertRow(blockInsertStmt, resultRelationDesc, slot,
						  onConflictAction, NULL /* ybctid */ ,
						  YBCFixTransactionSetting(resultRelationDesc,
												   transaction_setting),
						  true /* add_fk_reference_cache */ );
		return;
	}

	Oid			dboid = YBCGetDatabaseOid(resultRelationDesc);

	/*
	 * If estate->yb_es_is_single_row_modify_txn is true, try to execute the
	 * statement as a single row transaction (rather than a distributed
	 * transaction) if it is safe to do so. I.e. if we are in a single-statement
	 * transaction that targets a single row (i.e. single-row-modify txn), and
	 * there are no indices or triggers on the target table.
	 */
	YBCExecuteInsertForDb(dboid, resultRelationDesc, slot, onConflictAction,
						  NULL /* ybctid */ , transaction_setting);
}

/*
 * Return true if no CHECK constraint can reject the updated row.  Only the
 * SET columns change, so a constraint that reads none of them gives the same
 * result as it did for the existing row, which passed it.  A generated column
 * that reads a SET column would change too, but YbIocDoUpdateCapableRel falls
 * back in that case.
 *
 * This holds only if the constraint is validated and immutable.  The existing
 * row may violate a NOT VALID constraint, and PostgreSQL still checks it on
 * update.  A function such as now() can give a different result at update
 * time.
 */
static bool
YbIocCheckConstraintsUnaffected(Relation rel, Bitmapset *set_attrs,
								AttrNumber attr_offset)
{
	TupleConstr *constr = RelationGetDescr(rel)->constr;

	if (constr == NULL)
		return true;

	for (int i = 0; i < constr->num_check; i++)
	{
		ConstrCheck *check = &constr->check[i];
		Node *expr;
		Bitmapset *attrs = NULL;

		if (!check->ccvalid)
			return false;
		expr = stringToNode(check->ccbin);

		if (contain_mutable_functions(expr))
			return false;

		pull_varattnos_min_attr(expr, 1, &attrs, attr_offset + 1);
		/* A whole-row reference (attno 0) reads every column. */
		if (bms_is_member(InvalidAttrNumber - attr_offset, attrs) ||
			bms_overlap(attrs, set_attrs))
			return false;
	}
	return true;
}

/*
 * Return true if a SET value may be NULL.  For a Const, the check is exact.
 * A parameter becomes a Const only in a custom plan, which is built for one
 * execution.  In a generic plan, it stays a Param, which falls back.
 *
 * An excluded value comes from the proposed row, which ExecConstraints has
 * already checked.  So it is not NULL if its source column is NOT NULL.
 */
static bool
YbIocSetValueMaybeNull(TupleDesc desc, Expr *expr)
{
	expr = YbIocStripRelabel(expr);

	if (IsA(expr, Const))
		return ((Const *) expr)->constisnull;
	return !TupleDescAttr(desc, castNode(Var, expr)->varattno - 1)->attnotnull;
}

/*
 * Relation checks for DO UPDATE pushdown.  On a conflict, DocDB only writes
 * the SET values, and none of ExecUpdate runs.  So fall back if ExecUpdate
 * would do more for this relation:
 * - reject the row because of a NOT NULL, CHECK or partition constraint
 * - update a primary key column, which YB does as a delete plus an insert
 * - compute a generated column that reads a SET column
 *
 * Add any new relation check for DO UPDATE here, so they all stay in one
 * place.
 */
static bool
YbIocDoUpdateCapableRel(ResultRelInfo *resultRelInfo, EState *estate,
						ModifyTable *node)
{
	Relation rel = resultRelInfo->ri_RelationDesc;
	TupleDesc desc = RelationGetDescr(rel);
	AttrNumber attr_offset = YBGetFirstLowInvalidAttributeNumber(rel);
	Bitmapset *set_attrs = NULL;
	ListCell *lc_tle;
	ListCell *lc_col;

	Assert(list_length(node->onConflictSet) == list_length(node->onConflictCols));
	forboth(lc_tle, node->onConflictSet, lc_col, node->onConflictCols)
	{
		TargetEntry *tle = lfirst_node(TargetEntry, lc_tle);
		AttrNumber attno = lfirst_int(lc_col);

		/*
		 * DocDB does not enforce NOT NULL.  We cannot raise the error
		 * before sending the request either, because PostgreSQL raises it
		 * only on a conflict, and we know about a conflict only after
		 * DocDB answers.  So fall back if the value may be NULL.
		 */
		if (TupleDescAttr(desc, attno - 1)->attnotnull &&
			YbIocSetValueMaybeNull(desc, tle->expr))
			return false;

		set_attrs = bms_add_member(set_attrs, attno - attr_offset);
	}

	/*
	 * ExecConstraints checks NOT NULL on every column of the updated row, not
	 * only the SET columns.  A valid constraint already holds for the existing
	 * row, but a NOT VALID one may not, so fall back if there is one.
	 */
	for (int i = 0; i < desc->natts; i++)
	{
		CompactAttribute *attr = TupleDescCompactAttr(desc, i);

		if (attr->attnullability == ATTNULLABLE_INVALID)
			return false;
	}

	/*
	 * The SET list can be empty here.  The rewriter drops SET g = DEFAULT
	 * for a stored generated column, which can leave nothing to assign.
	 * DocDB rejects a request with no assignments.
	 */
	if (bms_is_empty(set_attrs))
		return false;

	if (YbIsPrimaryKeyUpdated(rel, set_attrs))
		return false;

	if (rel->rd_rel->relispartition &&
		yb_update_modifies_partition_key(rel, set_attrs))
		return false;

	if (!YbIocCheckConstraintsUnaffected(rel, set_attrs, attr_offset))
		return false;

	/*
	 * ExecGetExtraUpdatedCols lists the generated columns, stored or virtual,
	 * that read an updated column, which here means a SET column.  DocDB
	 * cannot recompute a stored one, nor enforce a CHECK or NOT NULL
	 * constraint on a virtual one, which ExecConstraints computes from the
	 * updated row.
	 */
	if (!bms_is_empty(ExecGetExtraUpdatedCols(resultRelInfo, estate)))
		return false;

	return true;
}

/*
 * Complete the IOC pushdown eligibility check in the executor, where metadata
 * for the opened target relation is available.
 *
 * Restricting the arbiter to the primary key and disallowing secondary indexes
 * ensures that DocDB can resolve the conflict in the insert write without
 * requiring separate index maintenance by the executor.
 */
static bool
YbIsIocPushdownCapableRel(ResultRelInfo *resultRelInfo, EState *estate,
						  ModifyTable *node)
{
	Relation rel = resultRelInfo->ri_RelationDesc;
	Oid pk_oid;

	if (!IsYBRelation(rel) ||
		IsCatalogRelation(rel) ||
		rel->rd_rel->relkind != RELKIND_RELATION ||
		YBRelHasSecondaryIndices(rel) ||
		(resultRelInfo->ri_TrigDesc &&
		 resultRelInfo->ri_TrigDesc->numtriggers > 0))
		return false;

	pk_oid = RelationGetPrimaryKeyIndex(rel, false /* deferrable_ok */ );
	if (!OidIsValid(pk_oid))
		return false;

	if (!(node->arbiterIndexes == NIL ||
		  (list_length(node->arbiterIndexes) == 1 &&
		   linitial_oid(node->arbiterIndexes) == pk_oid)))
		return false;

	if (node->onConflictAction == ONCONFLICT_UPDATE)
		return YbIocDoUpdateCapableRel(resultRelInfo, estate, node);
	return true;
}

/*
 * Resolve the planner hint into an execution strategy for this result
 * relation.  Pushdown replaces the PostgreSQL-side conflict check, so read
 * batching and index-only conflict reads apply only when pushdown is not used.
 * On that fallback path, batching and index-only reads are independent.
 */
void
YbInitIocStrategy(ResultRelInfo *resultRelInfo, EState *estate,
				  ModifyTable *node, int batch_size)
{
	Assert(node->operation == CMD_INSERT);

	if (node->ybInsertOnConflictPushdownPossible &&
		YbIsIocPushdownEnabled(node->onConflictAction) &&
		YbIsIocPushdownCapableRel(resultRelInfo, estate, node))
	{
		resultRelInfo->ri_ybUseIocPushdown = true;
		return;
	}

	if (YbIsInsertOnConflictReadBatchingPossible(resultRelInfo, batch_size))
		resultRelInfo->ri_ybIocBatchingPossible = true;

	if (IsYBRelation(resultRelInfo->ri_RelationDesc) &&
		node->onConflictAction == ONCONFLICT_NOTHING)
		resultRelInfo->ri_ybUseIndexOnlyScanForIocRead = true;
}

bool
YbIsInsertOnConflictReadBatchingPossible(ResultRelInfo *resultRelInfo,
										 int batch_size)
{
	/*
	 * TODO(jason): figure out how to enable triggers.
	 */
	if (batch_size == 0 ||
		!IsYBRelation(resultRelInfo->ri_RelationDesc) ||
		IsCatalogRelation(resultRelInfo->ri_RelationDesc) ||
		(resultRelInfo->ri_TrigDesc &&
		 (resultRelInfo->ri_TrigDesc->trig_delete_before_row ||
		  resultRelInfo->ri_TrigDesc->trig_delete_instead_row ||
		  resultRelInfo->ri_TrigDesc->trig_insert_before_row ||
		  resultRelInfo->ri_TrigDesc->trig_insert_instead_row ||
		  resultRelInfo->ri_TrigDesc->trig_update_before_row ||
		  resultRelInfo->ri_TrigDesc->trig_update_instead_row)))
	{
		return false;
	}

	TriggerDesc *trigdesc = resultRelInfo->ri_TrigDesc;

	if (!(trigdesc && (trigdesc->trig_delete_after_row ||
					   trigdesc->trig_insert_after_row ||
					   trigdesc->trig_update_after_row)))
		return true;

	/* Any non-FK after row triggers make batching not supported. */
	for (int i = 0; i < trigdesc->numtriggers; i++)
	{
		Trigger    *trig = &trigdesc->triggers[i];

		if (TRIGGER_FOR_AFTER(trig->tgtype) &&
			TRIGGER_FOR_ROW(trig->tgtype) &&
			RI_FKey_trigger_type(trig->tgfoid) == RI_TRIGGER_NONE)
			return false;
	}
	return true;
}

/*
 * Utility method to build a ybctid descriptor for a unique index.
 * This method is invoked in conjunction with storing ybctids in pggate, and
 * building a descriptor rather the ybctid itself saves us a copy.
 *
 * Note that the unique index may refer to either the primary key or a unique,
 * secondary index.
 */
YbcPgYBTupleIdDescriptor *
YBCBuildUniqueIndexYBTupleId(Relation unique_index, Datum *values, bool *nulls)
{
	Assert(IsYBRelation(unique_index));

	const bool	is_pkey = unique_index->rd_index->indisprimary;
	Oid			dboid = YBCGetDatabaseOid(unique_index);
	Oid			relfileNodeId;
	YbcPgTableDesc ybc_table_desc = NULL;
	TupleDesc	tupdesc;

	if (is_pkey)
	{
		Relation	main_table = RelationIdGetRelation(unique_index->rd_index->indrelid);

		relfileNodeId = YbGetRelfileNodeId(main_table);
		tupdesc = RelationGetDescr(main_table);
		RelationClose(main_table);
	}
	else
	{
		relfileNodeId = YbGetRelfileNodeId(unique_index);
		tupdesc = RelationGetDescr(unique_index);
	}

	HandleYBStatus(YBCPgGetTableDesc(dboid, relfileNodeId, &ybc_table_desc));
	const int	nattrs = IndexRelationGetNumberOfKeyAttributes(unique_index);
	YbcPgYBTupleIdDescriptor *result = YBCCreateYBTupleIdDescriptor(dboid,
																	relfileNodeId, nattrs + (is_pkey ? 0 : 1));
	YbcPgAttrValueDescriptor *next_attr = result->attrs;
	bool		has_null = false;

	for (int i = 0; i < nattrs; ++i)
	{
		AttrNumber	attnum;

		if (is_pkey)
		{
			/*
			 * Since Yugabyte tables are clustered on the primary key, the
			 * primary key reuses the attribute numbers of the table. This leads
			 * to cases where the primary key attribute numbers are neither
			 * contiguous nor in the same order as that of the main table.
			 * For example:
			 *  CREATE TABLE foo (a int, b int, c int, PRIMARY KEY (c, a));
			 * The table 'foo' would have the attribute numbers:
			 * a: 1, b: 2, c: 3
			 * while its primary key would have the attribute numbers:
			 * a: 1, c: 3
			 * The array of index col values supplied to this function is in the
			 * order defined by the index (primary key). For the above example,
			 * this would be [c, a]. Therefore, the column values have to be
			 * explicitly mapped to the attribute numbers of the main table.
			 * That is, the attribute numbers would have to be [3, 1] rather
			 * than [1, 2] as in the case of secondary indexes.
			 */
			attnum = unique_index->rd_index->indkey.values[i];
		}
		else
			attnum = i + 1;

		Oid			type_id = GetTypeId(attnum, tupdesc);

		next_attr->type_entity = YbDataTypeFromOidMod(attnum, type_id);
		next_attr->collation_id = ybc_get_attcollation(tupdesc, attnum);
		next_attr->attr_num = attnum;
		next_attr->datum = values[i];
		next_attr->is_null = nulls == NULL ? false : nulls[i];
		has_null = has_null || next_attr->is_null;
		YbcPgColumnInfo column_info = {0};

		HandleYBTableDescStatus(YBCPgGetColumnInfo(ybc_table_desc,
												   attnum,
												   &column_info), ybc_table_desc);
		YBSetupAttrCollationInfo(next_attr, &column_info);
		++next_attr;
	}

	/* Primary keys do not have the YBUniqueIdxKeySuffix attribute */
	if (!is_pkey)
	{
		/*
		 * If unique_index is not PK, this function should be used only for
		 * indexes that use nulls-not-distinct mode or for the index tuples with
		 * non-null values for all the index key columns. YBUniqueIdxKeySuffix
		 * is null in both these cases.
		 */
		Assert(unique_index->rd_index->indnullsnotdistinct || !has_null);
		YBCFillUniqueIndexNullAttribute(result);
	}

	return result;
}

static void
YBCForeignKeyReferenceCacheDeleteIndex(Relation index, Datum *values, bool *isnulls)
{
	Assert(index->rd_rel->relkind == RELKIND_INDEX);
	/* Only unique index can be used in foreign key constraints */
	if (!index->rd_index->indisprimary && index->rd_index->indisunique)
	{
		const int	nattrs = IndexRelationGetNumberOfKeyAttributes(index);

		/*
		 * Index with at least one NULL value can't be referenced by foreign key constraint,
		 * and can't be stored in cache, so ignore it.
		 */
		for (int i = 0; i < nattrs; ++i)
			if (isnulls[i])
				return;

		YbcPgYBTupleIdDescriptor *descr = YBCBuildUniqueIndexYBTupleId(index,
																	   values,
																	   NULL);

		HandleYBStatus(YBCPgForeignKeyReferenceCacheDelete(descr));
		pfree(descr);
	}
}

void
YBCExecuteInsertIndex(Relation index,
					  Datum *values,
					  bool *isnull,
					  Datum ybctid,
					  const uint64_t *backfill_write_time,
					  yb_bind_for_write_function callback,
					  void *indexstate)
{
	YBCExecuteInsertIndexForDb(YBCGetDatabaseOid(index),
							   index,
							   values,
							   isnull,
							   ybctid,
							   backfill_write_time,
							   callback,
							   indexstate);
}

void
YBCExecuteInsertIndexForDb(Oid dboid,
						   Relation index,
						   Datum *values,
						   bool *isnull,
						   Datum ybctid,
						   const uint64_t *backfill_write_time,
						   yb_bind_for_write_function callback,
						   void *indexstate)
{
	Assert(index->rd_rel->relkind == RELKIND_INDEX);
	Assert(ybctid != 0);

	/*
	 * YB: During an online schema change backfill, an insert into a user index
	 * must be a backfill write at the backfill time like the base-table
	 * insert: one batch cannot mix transactional and non-transactional
	 * ops.  This covers every index access method that reaches here.
	 */
	uint64_t	osc_backfill_time = yb_backfill_timestamp;

	if (backfill_write_time == NULL && osc_backfill_time != 0 &&
		!IsSystemRelation(index))
		backfill_write_time = &osc_backfill_time;

	const bool	is_backfill = (backfill_write_time != NULL);
	const bool	is_non_distributed_txn_write = (is_backfill ||
												(!IsSystemRelation(index) &&
												 yb_disable_transactional_writes));

	YbcPgStatement insert_stmt =
		YbNewInsertForDb(dboid, index,
						 is_non_distributed_txn_write ? YB_NON_TRANSACTIONAL : YB_TRANSACTIONAL);

	callback(insert_stmt, indexstate, index, values, isnull,
			 RelationGetNumberOfAttributes(index),
			 ybctid, true /* ybctid_as_value */ );

	/*
	 * For non-unique indexes the primary-key component (base tuple id) already
	 * guarantees uniqueness, so no need to read and check it in DocDB.
	 */
	if (!index->rd_index->indisunique)
		HandleYBStatus(YBCPgInsertStmtSetUpsertMode(insert_stmt));

	if (is_backfill)
	{
		HandleYBStatus(YBCPgInsertStmtSetIsBackfill(insert_stmt,
													true /* is_backfill */ ));
		/*
		 * For index backfill, set write hybrid time to a time in the past.
		 * This is to guarantee that backfilled writes are temporally before
		 * any online writes.
		 */
		HandleYBStatus(YBCPgInsertStmtSetWriteTime(insert_stmt,
												   *backfill_write_time));
	}

	/* Execute the insert and clean up. */
	YBCApplyWriteStmt(insert_stmt, index);
}

bool
YBCExecuteDelete(Relation rel,
				 TupleTableSlot *planSlot,
				 List *returning_columns,
				 bool target_tuple_fetched,
				 YbcPgTransactionSetting transaction_setting,
				 bool changingPart,
				 bool persist_missing_row,
				 EState *estate)
{
	TupleDesc	tupleDesc = RelationGetDescr(rel);
	Datum		ybctid;

	/* YB_SINGLE_SHARD_TRANSACTION always implies target tuple wasn't fetched. */
	Assert((transaction_setting != YB_SINGLE_SHARD_TRANSACTION) || !target_tuple_fetched);

	YbcPgStatement delete_stmt = YbNewDelete(rel, transaction_setting);

	if (persist_missing_row)
		HandleYBStatus(YBCPgDeleteStmtSetIsPersistNeeded(delete_stmt, true));

	/*
	 * Look for ybctid. Raise error if ybctid is not found.
	 *
	 * Retrieve ybctid from the slot if possible, otherwise generate it
	 * from tuple values.
	 */
	if (target_tuple_fetched)
		ybctid = YBCGetYBTupleIdFromSlot(planSlot);
	else
	{
		ybctid = YBCComputeYBTupleIdFromSlot(rel, planSlot);

		/* A key value too wide for its column matches no row. */
		if (ybctid == 0)
		{
			YBCPgDeleteStatement(delete_stmt);
			return false;
		}
	}

	if (ybctid == 0)
	{
		ereport(ERROR,
				(errcode(ERRCODE_UNDEFINED_COLUMN),
				 errmsg("missing column ybctid in DELETE request")));
	}

	TABLETUPLE_YBCTID(planSlot) = ybctid;
	MemoryContext oldContext = MemoryContextSwitchTo(GetPerTupleMemoryContext(estate));

	/* Bind ybctid to identify the current row. */
	YbcPgExpr	ybctid_expr = YBCNewConstant(delete_stmt, BYTEAOID, InvalidOid, ybctid,
											 false /* is_null */ );

	HandleYBStatus(YBCPgDmlBindColumn(delete_stmt, YBTupleIdAttributeNumber, ybctid_expr));

	MemoryContextSwitchTo(oldContext);

	/* Delete row from foreign key cache */
	YBCPgDeleteFromForeignKeyReferenceCache(YbGetRelfileNodeId(rel), ybctid);

	/* Execute the statement. */
	int			rows_affected_count = 0;

	/*
	 * TODO (deepthi): Remove this hacky fix once #9592 is fixed
	 */
	if (changingPart)
	{
		/*
		 * This delete is part of the DELETE+INSERT done while UPDATing the
		 * partition key of a row such that it moves from one partition to
		 * another. Only if the DELETE actually removes a row, should the
		 * corresponding INSERT take place. In case of #9592 we cannot assume
		 * that a non-single row transaction always deleted an existing
		 * value. Hence until #9592 is fixed, if the delete is part of moving
		 * a row across partitions, pass &rows_affected_count even if this
		 * is not a single row transaction.
		 */
		YBCExecWriteStmt(delete_stmt, rel, &rows_affected_count);
		/* Cleanup. */
		YBCPgDeleteStatement(delete_stmt);

		return rows_affected_count > 0;
	}

	/*
	 * Instruct DocDB to return data from the columns required to evaluate
	 * returning clause expressions.
	 */
	YbDmlAppendTargets(returning_columns, delete_stmt);

	/*
	 * For system tables, mark tuple for invalidation from system caches
	 * at next command boundary.
	 *
	 * Do this now so if there is an error with delete we will re-query to get
	 * the correct state from the master.
	 */
	if (IsCatalogRelation(rel))
	{
		MarkCurrentCommandUsed();
		if (!target_tuple_fetched)
		{
			bool		shouldFree;
			HeapTuple	tuple = ExecFetchSlotHeapTuple(planSlot, false, &shouldFree);

			CacheInvalidateHeapTuple(rel, tuple, NULL);
			if (shouldFree)
				pfree(tuple);
		}
		else
		{
			/*
			 * We do not know what tuple to invalidate, and thus we have
			 * to invalidate the whole relation.
			 * This is a usual case when tuple is deleted due to an explicit
			 * DML, like DELETE FROM pg_xxx.
			 */
			CacheInvalidateCatalog(RelationGetRelid(rel));
		}
	}

	/*
	 * Asking for the affected-row count makes the write non-bufferable.  A
	 * blind tombstone is written whether or not the row exists, so the count
	 * is meaningless for it.
	 */
	YBCExecWriteStmt(delete_stmt,
					 rel,
					 (target_tuple_fetched || persist_missing_row) ?
					 NULL : &rows_affected_count);

	/*
	 * Fetch values of the columns required to evaluate returning clause
	 * expressions. They are put into the slot Postgres uses to evaluate
	 * the RETURNING clause later on.
	 */
	if (returning_columns && rows_affected_count > 0)
	{
		bool		has_data = false;
		YbcPgSysColumns syscols;

		/*
		 * TODO Currently all delete requests sent to DocDB have ybctid and
		 * hence affect at most one row. It does not have to be that way,
		 * if the WHERE expressions all are pushed down, DocDB can iterate over
		 * the table and delete the rows satisfying the condition.
		 * Once implemented, there will be the case when we need to fetch
		 * multiple rows here. The problem is that by protocol ExecuteDelete
		 * returns one tuple at a time, and getting called again.
		 * That problem can be addressed by storing fetch state with the
		 * statement state and shortcut to emitting another tuple when the
		 * function is called again.
		 */
		Assert(rows_affected_count == 1);
		HandleYBStatus(YBCPgDmlFetch(delete_stmt,
									 tupleDesc->natts,
									 (uint64_t *) planSlot->tts_values,
									 planSlot->tts_isnull,
									 &syscols,
									 &has_data));
		Assert(has_data);
		/*
		 * The YBCPgDmlFetch function does not necessarily fetch all the
		 * attributes, only those we requested. This is planner's responsibility
		 * to ensure that returning_columns contains all the
		 * attributes that may be referenced during subsequent evaluations.
		 */
		planSlot->tts_nvalid = tupleDesc->natts;
		planSlot->tts_flags &= ~TTS_FLAG_EMPTY;

		/*
		 * The Result is getting dummy TLEs in place of missing attributes,
		 * so we should fix the tuple table slot's descriptor before
		 * the RETURNING clause expressions are evaluated.
		 */
		planSlot->tts_tupleDescriptor = CreateTupleDescCopyConstr(tupleDesc);
	}

	/* Cleanup. */
	YBCPgDeleteStatement(delete_stmt);

	return target_tuple_fetched || rows_affected_count > 0;
}

void
YBCExecuteDeleteIndex(Relation index,
					  Datum *values,
					  bool *isnull,
					  Datum ybctid,
					  bool persist_missing_row,
					  yb_bind_for_write_function callback,
					  void *indexstate)
{
	Assert(index->rd_rel->relkind == RELKIND_INDEX);

	YbcPgStatement delete_stmt = YbNewDelete(index, YB_TRANSACTIONAL);

	callback(delete_stmt, indexstate, index, values, isnull,
			 IndexRelationGetNumberOfKeyAttributes(index),
			 ybctid, false /* ybctid_as_value */ );

	YBCForeignKeyReferenceCacheDeleteIndex(index, values, isnull);

	/*
	 * If index backfill hasn't finished yet, deletes to the index should be
	 * persisted.  Normally, deletes aren't persisted when they can be
	 * optimized out, but that breaks correctness if there's a pending
	 * backfill.
	 * TODO(jason): consider issue #6812.  We may be able to avoid persisting
	 * deletes when indisready is false.
	 * TODO(jason): consider how this will unnecessarily cause deletes to be
	 * persisted when online dropping an index (issue #4936).
	 *
	 * persist_missing_row forces the same for a valid index: the capture
	 * trigger's tombstone must hide a backfill write of the entry at an
	 * earlier hybrid time that has not landed yet.
	 */
	if (persist_missing_row ||
		(!*YBCGetGFlags()->ysql_disable_index_backfill && !index->rd_index->indisvalid))
		HandleYBStatus(YBCPgDeleteStmtSetIsPersistNeeded(delete_stmt, true));

	YBCApplyWriteStmt(delete_stmt, index);
}

/*
 * YbExecInsertRow -- insert one row into a table and its indexes.
 *
 * Checks NOT NULL and CHECK constraints, like ExecInsert, but without a
 * ModifyTable node: no RETURNING, ON CONFLICT, partition routing or row
 * triggers.  Stored generated columns are not computed; the slot must already
 * hold their values.  Primary key and unique index violations are raised by
 * DocDB when the buffered writes are flushed, not by this call.
 */
void
YbExecInsertRow(ResultRelInfo *resultRelInfo, TupleTableSlot *slot,
				EState *estate)
{
	Relation	rel = resultRelInfo->ri_RelationDesc;

	if (RelationGetDescr(rel)->constr)
		ExecConstraints(resultRelInfo, slot, estate, NULL /* mtstate */ );

	YBCExecuteInsert(rel, slot, ONCONFLICT_NONE);

	if (resultRelInfo->ri_NumIndices > 0)
		ExecInsertIndexTuples(resultRelInfo, estate, 0 /* options */ , slot,
							  NIL /* arbiterIndexes */ ,
							  NULL /* specConflict */ );
}

/*
 * YbExecBlindDeleteRow -- write tombstones for one row of a table and its
 * index entries, whether or not the row exists.
 *
 * The base ybctid and the index keys are computed from the slot's values, not
 * read by a scan, so this requires a table with a primary key.  The tombstones
 * are persisted even for a missing row, so that they hide a backfill write of
 * the row at an earlier hybrid time that has not landed yet.
 */
void
YbExecBlindDeleteRow(ResultRelInfo *resultRelInfo, TupleTableSlot *slot,
					 EState *estate)
{
	Relation	rel = resultRelInfo->ri_RelationDesc;

	Assert(OidIsValid(RelationGetPrimaryKeyIndex(rel, false /* deferrable_ok */ )));

	slot_getallattrs(slot);

	/*
	 * Always transactional, so the tombstones commit atomically with the
	 * statement that caused them.  YBCExecuteDelete stores the computed
	 * ybctid back on the slot.
	 */
	YBCExecuteDelete(rel, slot, NIL /* returning_columns */ ,
					 false /* target_tuple_fetched */ ,
					 YB_TRANSACTIONAL,
					 false /* changingPart */ ,
					 true /* persist_missing_row */ , estate);

	if (YBCRelInfoHasSecondaryIndices(resultRelInfo))
	{
		Datum		ybctid = YBCGetYBTupleIdFromSlot(slot);
		bool		shouldFree;
		HeapTuple	tuple = ExecFetchSlotHeapTuple(slot, false, &shouldFree);

		ExecDeleteIndexTuples(resultRelInfo, ybctid, tuple,
							  true /* persist_missing_row */ , estate);

		if (shouldFree)
			pfree(tuple);
	}
}

bool
YBCExecuteUpdate(ResultRelInfo *resultRelInfo,
				 TupleTableSlot *planSlot,
				 TupleTableSlot *slot,
				 HeapTuple oldtuple,
				 EState *estate,
				 ModifyTable *mt_plan,
				 bool target_tuple_fetched,
				 YbcPgTransactionSetting transaction_setting,
				 Bitmapset *updatedCols,
				 bool canSetTag)
{
	/* The input heap tuple's descriptor */
	Relation	rel = resultRelInfo->ri_RelationDesc;

	/* The target table tuple's descriptor */
	TupleDesc	outputTupleDesc = RelationGetDescr(rel);
	Oid			relid = RelationGetRelid(rel);
	Datum		ybctid;


	/* YB_SINGLE_SHARD_TRANSACTION always implies target tuple wasn't fetched. */
	Assert((transaction_setting != YB_SINGLE_SHARD_TRANSACTION) || !target_tuple_fetched);

	/* Update the tuple with table oid */
	slot->tts_tableOid = RelationGetRelid(rel);

	YbcPgStatement update_stmt = YbNewUpdate(rel, transaction_setting);

	/*
	 * Look for ybctid. Raise error if ybctid is not found.
	 *
	 * Retrieve ybctid from the slot if possible, otherwise generate it
	 * from tuple values.
	 */
	if (target_tuple_fetched)
		ybctid = YBCGetYBTupleIdFromSlot(planSlot);
	else
	{
		ybctid = YBCComputeYBTupleIdFromSlot(rel, slot);

		/* A key value too wide for its column matches no row. */
		if (ybctid == 0)
		{
			YBCPgDeleteStatement(update_stmt);
			return false;
		}
	}

	if (ybctid == 0)
		ereport(ERROR,
				(errcode(ERRCODE_UNDEFINED_COLUMN),
				 errmsg("missing column ybctid in UPDATE request")));

	TABLETUPLE_YBCTID(slot) = ybctid;
	YBCBindTupleId(update_stmt, ybctid);

	/* Assign new values to the updated columns for the current row. */
	AttrNumber	minattr = YBGetFirstLowInvalidAttributeNumber(rel);
	bool		whole_row = bms_is_member(InvalidAttrNumber, updatedCols);
	ListCell   *pushdown_lc = list_head(mt_plan->ybPushdownTlist);

	for (int idx = 0; idx < outputTupleDesc->natts; idx++)
	{
		FormData_pg_attribute *att_desc = TupleDescAttr(outputTupleDesc, idx);

		AttrNumber	attnum = att_desc->attnum;
		int32_t		type_id = att_desc->atttypid;

		/* Skip virtual (system) and dropped columns */
		if (!IsRealYBColumn(rel, attnum))
			continue;

		if (!whole_row && !bms_is_member(attnum - minattr, updatedCols))
			continue;

		/*
		 * Regular updates should not mention primary key columns, as they are
		 * supposed to go through YBCExecuteUpdateReplace routine.
		 */
		Assert(!bms_is_member(attnum - minattr, YBGetTablePrimaryKeyBms(rel)));

		/* Assign this attr's value, handle expression pushdown if needed. */
		if (pushdown_lc != NULL &&
			((TargetEntry *) lfirst(pushdown_lc))->resno == attnum)
		{
			TargetEntry *tle = (TargetEntry *) lfirst(pushdown_lc);
			Expr	   *expr = YbExprInstantiateExprs(tle->expr, estate);
			MemoryContext oldContext = MemoryContextSwitchTo(GetPerTupleMemoryContext(estate));
			YbcPgExpr	ybc_expr = YBCNewEvalExprCall(update_stmt, expr);

			HandleYBStatus(YBCPgDmlAssignColumn(update_stmt, attnum, ybc_expr));

			pushdown_lc = lnext(mt_plan->ybPushdownTlist, pushdown_lc);
			MemoryContextSwitchTo(oldContext);
		}
		else
		{
			MemoryContext oldContext = MemoryContextSwitchTo(GetPerTupleMemoryContext(estate));
			bool		is_null = false;
			Datum		d = slot_getattr(slot, attnum, &is_null);

			/*
			 * For system relations, since we assign values to non-primary-key
			 * columns only, pass InvalidOid as collation_id to skip computing
			 * collation sortkeys.
			 */
			Oid			collation_id = (IsCatalogRelation(rel) ?
										InvalidOid :
										YBEncodingCollation(update_stmt,
															attnum,
															att_desc->attcollation));
			YbcPgExpr	ybc_expr = YBCNewConstant(update_stmt, type_id, collation_id, d, is_null);

			HandleYBStatus(YBCPgDmlAssignColumn(update_stmt, attnum, ybc_expr));
			MemoryContextSwitchTo(oldContext);
		}
	}

	/*
	 * Instruct DocDB to return data from the columns required to evaluate
	 * returning clause expressions.
	 */
	YbDmlAppendTargets(mt_plan->ybReturningColumns, update_stmt);

	/* Column references to prepare data to evaluate pushed down expressions */
	YbAppendPrimaryColumnRefs(update_stmt, mt_plan->ybColumnRefs);

	/* Execute the statement. */

	/*
	 * If target tuple wasn't fetched, ybctid is constructed from values extracted
	 * from the where clause, so there is no guarantee that row exists and we
	 * need to retrieve this from the DocDB.
	 * Otherwise the ybctid was obtained from DocDB, and it is known beforehand
	 * thet row exists and will be affected by the operation.
	 */
	int			rows_affected_count = target_tuple_fetched ? 1 : 0;

	/*
	 * Check if the statement can be batched.
	 *
	 * In general, it can not if we need any information from the response to
	 * finish update processing.
	 *
	 * A number of thing are to be done after the modification is applied:
	 * increment the number of rows afecteded by the statement; update the
	 * secondary indexes, run after row update triggers, evaluate the returning
	 * clause.
	 *
	 * If the statement has fetched target tuple, we already have the
	 * information: as explained above, number of rows affected is 1, and the
	 * tuple needed to accomplish the rest of the tasks is the one that has been
	 * emitted by the subplan.
	 *
	 * But if the statement did not fetch target tuple, we can only batch if the
	 * statement does not change the number of rows affected (the case if the
	 * canSetTag flag is false) AND the statement updates no indexed columns AND
	 * table has no AFTER ROW UPDATE triggers AND there is no RETURNING clause.
	 *
	 * Currently we always fetch target tuple if the statement affects
	 * indexed columns or table has AFTER ROW UPDATE triggers, so only
	 * the first and the last conditions are checked here.
	 */
	bool		can_batch_update = (target_tuple_fetched ||
									(!canSetTag &&
									 resultRelInfo->ri_returningList == NIL));

	/*
	 * For system tables, mark tuple pair for invalidation from system caches
	 * at next command boundary. Do this now so if there is an error with the
	 * update we will re-query to get the correct state from the master.
	 */
	if (IsCatalogRelation(rel))
	{
		MarkCurrentCommandUsed();
		if (oldtuple)
		{
			bool		shouldFree;

			/* tuple will be used transitorily, don't materialize it */
			HeapTuple	tuple = ExecFetchSlotHeapTuple(slot, false, &shouldFree);

			CacheInvalidateHeapTuple(rel, oldtuple, tuple);
			if (shouldFree)
				pfree(tuple);
		}
		else
		{
			/*
			 * We do not know what tuple to invalidate, and thus we have
			 * to invalidate the whole relation.
			 * This is a sometimes the case when tuple is updated due to an explicit
			 * DML, like UPDATE pg_xxx SET ...
			 */
			CacheInvalidateCatalog(relid);
		}
	}

	/* If update batching is allowed, then ignore rows_affected_count. */
	YBCExecWriteStmt(update_stmt,
					 rel,
					 can_batch_update ? NULL : &rows_affected_count);

	/*
	 * Fetch values of the columns required to evaluate returning clause
	 * expressions. They are put into the slot Postgres uses to evaluate
	 * the RETURNING clause later on.
	 */
	if (mt_plan->ybReturningColumns && rows_affected_count > 0)
	{
		Datum	   *values = planSlot->tts_values;
		bool	   *isnull = planSlot->tts_isnull;
		bool		has_data = false;
		YbcPgSysColumns syscols;

		/*
		 * TODO Currently all update requests sent to DocDB have ybctid and
		 * hence affect at most one row. It does not have to be that way,
		 * if the SET and WHERE expressions all are pushed down, DocDB can
		 * iterate over the table and update the rows satisfying the condition.
		 * Once implemented, there will be the case when we need to fetch
		 * multiple rows here. The problem is that by protocol ExecuteUpdate
		 * returns one tuple at a time, and getting called again.
		 * That problem can be addressed by storing fetch state with the
		 * statement state and shortcut to emitting another tuple when the
		 * function is called again.
		 */
		Assert(rows_affected_count == 1);
		HandleYBStatus(YBCPgDmlFetch(update_stmt,
									 outputTupleDesc->natts,
									 (uint64_t *) values,
									 isnull,
									 &syscols,
									 &has_data));

		Assert(has_data);
		/*
		 * The YBCPgDmlFetch function does not necessarily fetch all the
		 * attributes, only those we requested. This is planner's responsibility
		 * to ensure that mt_plan->ybReturningColumns contains all the
		 * attributes that may be referenced during subsequent evaluations.
		 */
		planSlot->tts_nvalid = outputTupleDesc->natts;
		planSlot->tts_flags &= ~TTS_FLAG_EMPTY;

		/*
		 * The Result is getting dummy TLEs in place of missing attributes,
		 * so we should fix the tuple table slot's descriptor before
		 * the RETURNING clause expressions are evaluated.
		 */
		planSlot->tts_tupleDescriptor = CreateTupleDescCopyConstr(outputTupleDesc);
	}

	/* Cleanup. */
	YBCPgDeleteStatement(update_stmt);

	/*
	 * If the relation has indexes, save the ybctid to insert the updated row into the indexes.
	 */
	if (YBRelHasSecondaryIndices(rel))
	{
		TABLETUPLE_YBCTID(slot) = ybctid;
	}

	/*
	 * For batched statements rows_affected_count remains at its initial value:
	 * 0 if a single row statement, 1 otherwise.
	 * Former would effectively break further evaluation, so there should be no
	 * secondary indexes, after row update triggers, nor returning clause.
	 */
	return rows_affected_count > 0;
}

void
YBCExecuteUpdateIndex(Relation index,
					  Datum *values,
					  bool *isnull,
					  Datum oldYbctid,
					  Datum newYbctid,
					  yb_assign_for_write_function callback)
{
	Assert(index->rd_rel->relkind == RELKIND_INDEX);

	YbcPgStatement update_stmt = YbNewUpdate(index, YB_TRANSACTIONAL);

	callback(update_stmt, index, values, isnull,
			 RelationGetNumberOfAttributes(index),
			 oldYbctid, newYbctid);

	YBCApplyWriteStmt(update_stmt, index);
}

bool
YBCExecuteUpdateLoginAttempts(Oid roleid,
							  int failed_attempts,
							  char rolprfstatus)
{
	Datum		ybctid;
	HeapTuple	tuple = yb_get_role_profile_tuple_by_role_oid(roleid);
	Relation	rel = relation_open(YbRoleProfileRelationId, AccessShareLock);
	TupleDesc	inputTupleDesc = rel->rd_att;
	TupleDesc	outputTupleDesc = RelationGetDescr(rel);
	TupleTableSlot *slot;

	/* Create update statement. */
	YbcPgStatement update_stmt = YbNewUpdate(rel, YB_SINGLE_SHARD_TRANSACTION);

	/*
	 * Look for ybctid. Raise error if ybctid is not found.
	 *
	 * Retrieve ybctid from the slot if possible, otherwise generate it
	 * from tuple values.
	 */
	slot = MakeSingleTupleTableSlot(inputTupleDesc, &TTSOpsHeapTuple);
	ExecStoreHeapTuple(tuple, slot, false);
	ybctid = TABLETUPLE_YBCTID(slot) = YBCComputeYBTupleIdFromSlot(rel, slot);
	ExecDropSingleTupleTableSlot(slot);

	if (ybctid == 0)
		ereport(ERROR,
				(errcode(ERRCODE_UNDEFINED_COLUMN),
				 errmsg("missing column ybctid in UPDATE request")));

	YBCBindTupleId(update_stmt, ybctid);

	for (int idx = 0; idx < outputTupleDesc->natts; idx++)
	{
		FormData_pg_attribute *att_desc = TupleDescAttr(outputTupleDesc, idx);
		AttrNumber	attnum = att_desc->attnum;
		int32_t		type_id = att_desc->atttypid;
		Datum		d;

		if (attnum == Anum_pg_yb_role_profile_rolprffailedloginattempts)
			d = Int16GetDatum(failed_attempts);
		else if (attnum == Anum_pg_yb_role_profile_rolprfstatus)
			d = CharGetDatum(rolprfstatus);
		else
			continue;

		YbcPgExpr	ybc_expr = YBCNewConstant(update_stmt,
											  type_id,
											  InvalidOid,
											  d,
											  false);

		HandleYBStatus(YBCPgDmlAssignColumn(update_stmt, attnum, ybc_expr));
	}

	/* Execute the statement. */
	int			rows_affected_count = 0;

	YBCExecWriteStmt(update_stmt,
					 rel,
					 &rows_affected_count);

	/* Cleanup. */
	YBCPgDeleteStatement(update_stmt);

	relation_close(rel, AccessShareLock);
	return rows_affected_count > 0;
}

void
YBCExecuteUpdateReplace(Relation rel,
						TupleTableSlot *planSlot,
						TupleTableSlot *slot,
						EState *estate)
{
	YBCExecuteDelete(rel,
					 planSlot,
					 NIL /* returning_columns */ ,
					 true /* target_tuple_fetched */ ,
					 YB_TRANSACTIONAL,
					 false /* changingPart */ ,
					 false /* persist_missing_row */ ,
					 estate);

	/* Update the tuple with table oid */
	slot->tts_tableOid = RelationGetRelid(rel);

	YBCExecuteInsert(rel,
					 slot,
					 ONCONFLICT_NONE);
}

void
YBCDeleteSysCatalogTuple(Relation rel, HeapTuple tuple)
{
	if (HEAPTUPLE_YBCTID(tuple) == 0)
		ereport(ERROR,
				(errcode(ERRCODE_UNDEFINED_COLUMN),
				 errmsg("missing column ybctid in DELETE request to Yugabyte database")));

	/* For a catalog table, we should never allow skip intents write */
	Assert(!YbGetSkipIntentsOptimizationInfoWrite(rel).skip_intents);
	YbcPgStatement delete_stmt = YbNewDelete(rel, YB_TRANSACTIONAL);

	/* Bind ybctid to identify the current row. */
	YbcPgExpr	ybctid_expr = YBCNewConstant(delete_stmt, BYTEAOID, InvalidOid,
											 HEAPTUPLE_YBCTID(tuple), false /* is_null */ );

	/* Delete row from foreign key cache */
	YBCPgDeleteFromForeignKeyReferenceCache(YbGetRelfileNodeId(rel), HEAPTUPLE_YBCTID(tuple));

	HandleYBStatus(YBCPgDmlBindColumn(delete_stmt, YBTupleIdAttributeNumber, ybctid_expr));

	/*
	 * Mark tuple for invalidation from system caches at next command
	 * boundary. Do this now so if there is an error with delete we will
	 * re-query to get the correct state from the master.
	 */
	MarkCurrentCommandUsed();
	CacheInvalidateHeapTuple(rel, tuple, NULL);

	YBCApplyWriteStmt(delete_stmt, rel);
}

void
YBCUpdateSysCatalogTuple(Relation rel, HeapTuple oldtuple, HeapTuple tuple)
{
	YBCUpdateSysCatalogTupleForDb(YBCGetDatabaseOid(rel), rel, oldtuple, tuple);
}

void
YBCUpdateSysCatalogTupleForDb(Oid dboid, Relation rel, HeapTuple oldtuple,
							  HeapTuple tuple)
{
	/* For a catalog table, we should never allow skip intents write */
	Assert(!YbGetSkipIntentsOptimizationInfoWrite(rel).skip_intents);

	TupleDesc	tupleDesc = RelationGetDescr(rel);
	int			natts = RelationGetNumberOfAttributes(rel);
	YbcPgStatement update_stmt = YbNewUpdateForDb(dboid, rel, YB_TRANSACTIONAL);

	AttrNumber	minattr = YBGetFirstLowInvalidAttributeNumber(rel);
	Bitmapset  *pkey = YBGetTablePrimaryKeyBms(rel);

	/* Bind the ybctid to the statement. */
	Assert(HEAPTUPLE_YBCTID(tuple));
	YBCBindTupleId(update_stmt, HEAPTUPLE_YBCTID(tuple));

	/* Assign values to the non-primary-key columns to update the current row. */
	for (int idx = 0; idx < natts; idx++)
	{
		AttrNumber	attnum = TupleDescAttr(tupleDesc, idx)->attnum;

		/* Skip primary-key columns */
		if (bms_is_member(attnum - minattr, pkey))
		{
			continue;
		}

		bool		is_null = false;
		Datum		d = heap_getattr(tuple, attnum, tupleDesc, &is_null);

		/*
		 * Since we might get this tuple from the catcache, the attributes might
		 * be TOASTed. If so, we need to detoast them before sending them to DocDB.
		 */
		if (!is_null && TupleDescAttr(tupleDesc, idx)->attlen == -1)
		{
			d = PointerGetDatum(PG_DETOAST_DATUM(d));
		}
		/*
		 * Since we are assign values to non-primary-key columns, pass InvalidOid as
		 * collation_id to skip computing collation sortkeys.
		 */
		YbcPgExpr	ybc_expr = YBCNewConstant(update_stmt,
											  TupleDescAttr(tupleDesc, idx)->atttypid,
											  InvalidOid /* collation_id */ ,
											  d,
											  is_null);

		HandleYBStatus(YBCPgDmlAssignColumn(update_stmt, attnum, ybc_expr));
	}

	/*
	 * Mark old tuple for invalidation from system caches at next command
	 * boundary, and mark the new tuple for invalidation in case we abort.
	 * In case when there is no old tuple, we will invalidate with the
	 * new tuple at next command boundary instead. Do these now so if there
	 * is an error with update we will re-query to get the correct state
	 * from the master.
	 */
	MarkCurrentCommandUsed();
	if (oldtuple)
		CacheInvalidateHeapTuple(rel, oldtuple, tuple);
	else
		CacheInvalidateHeapTuple(rel, tuple, NULL);

	/* Execute the statement and clean up */
	YBCApplyWriteStmt(update_stmt, rel);
}

bool
YBCRelInfoHasSecondaryIndices(ResultRelInfo *resultRelInfo)
{
	return (resultRelInfo->ri_NumIndices > 1 ||
			(resultRelInfo->ri_NumIndices == 1 &&
			 !resultRelInfo->ri_IndexRelationDescs[0]->rd_index->indisprimary));
}

/*
 * Returns whether inserts into this result relation may use upsert mode
 * (blind writes).  Call it only for a statement that asked for upsert mode,
 * because when the relation is unsafe it also warns or errors (see below).
 *
 * is_copy_replace says how the statement asked for it: true for COPY ...
 * WITH (REPLACE), false for the yb_enable_upsert_mode setting (COPY or
 * INSERT).  It decides what happens when the relation is unsafe, i.e. has
 * secondary indexes, triggers, or rules (see YBIsUpsertUnsafeOnRel()): true
 * raises an error; false emits a warning, and the caller falls back to a
 * normal insert.
 *
 * A partitioned target routes each row to a leaf partition, which can have
 * its own indexes or triggers, so callers must ask about each partition that
 * rows are routed to, not only about the target.  The answer is cached in the
 * ResultRelInfo, so each relation is checked, and warned about, once per
 * statement.
 */
bool
YbCanUseUpsertMode(ResultRelInfo *resultRelInfo, bool is_copy_replace)
{
	Relation	rel = resultRelInfo->ri_RelationDesc;

	if (resultRelInfo->ri_ybUpsertModeChecked)
		return resultRelInfo->ri_ybUpsertModeAllowed;

	resultRelInfo->ri_ybUpsertModeChecked = true;
	resultRelInfo->ri_ybUpsertModeAllowed = !YBIsUpsertUnsafeOnRel(rel);

	if (!resultRelInfo->ri_ybUpsertModeAllowed)
	{
		if (is_copy_replace)
			ereport(ERROR,
					(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
					 errmsg("COPY with REPLACE is not supported on "
							"table \"%s\" because it has secondary "
							"indexes, triggers, or foreign key "
							"constraints", RelationGetRelationName(rel)),
					 errhint("Consider using INSERT ... ON CONFLICT "
							 "for true upsert semantics instead.")));
		ereport(WARNING,
				(errmsg("upsert mode disabled for table \"%s\" "
						"because it has secondary indexes, "
						"triggers, or foreign key constraints",
						RelationGetRelationName(rel)),
				 errhint("Consider using INSERT ... ON CONFLICT "
						 "for true upsert semantics instead.")));
	}

	return resultRelInfo->ri_ybUpsertModeAllowed;
}

int
YBCRelInfoGetSecondaryIndicesCount(ResultRelInfo *resultRelInfo)
{
	int			count = 0;

	for (int i = 0; i < resultRelInfo->ri_NumIndices; i++)
	{
		Relation	index = resultRelInfo->ri_IndexRelationDescs[i];

		if (index->rd_index->indisprimary)
		{
			continue;
		}

		++count;
	}

	return count;
}

/*
 * Returns whether inserting a row writes exactly one entry to each secondary
 * index.
 */
bool
YbSecondaryIndicesGetOneEntryPerRow(ResultRelInfo *resultRelInfo)
{
	for (int i = 0; i < resultRelInfo->ri_NumIndices; i++)
	{
		Relation	index = resultRelInfo->ri_IndexRelationDescs[i];
		IndexInfo  *indexInfo = resultRelInfo->ri_IndexRelationInfo[i];

		if (index->rd_index->indisprimary)
			continue;

		/*
		 * Partial and not-yet-ready indexes skip rows, ybgin writes one entry
		 * per key, and DocDB writes ybhnsw entries along with the row.
		 */
		if (indexInfo->ii_Predicate != NIL || !indexInfo->ii_ReadyForInserts ||
			indexInfo->ii_Am != LSM_AM_OID)
			return false;
	}

	return true;
}

/*
 * This code is authored by upstream PG and moved from ExecInsertIndexTuples in
 * order to be reused in various other places by YB.
 */
bool
YbIsPartialIndexPredicateSatisfied(IndexInfo *indexInfo, EState *estate)
{
	ExprState  *predicate;

	/*
	 * If predicate state not set up yet, create it (in the estate's
	 * per-query context)
	 */
	predicate = indexInfo->ii_PredicateState;
	if (predicate == NULL)
	{
		predicate = ExecPrepareQual(indexInfo->ii_Predicate, estate);
		indexInfo->ii_PredicateState = predicate;
	}

	/* Skip this index-update if the predicate isn't satisfied */
	return ExecQual(predicate, GetPerTupleExprContext(estate));
}
