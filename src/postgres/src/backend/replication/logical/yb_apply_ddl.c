/*-------------------------------------------------------------------------
 *
 * yb_apply_ddl.c
 *	  Replay of DDL queued by the publisher, inside the apply transaction.
 *
 * The publisher runs the yb_xcluster_ddl_replication extension in its source
 * role, which inserts one row per DDL into its ddl_queue table from within the
 * DDL's own transaction.  The table is published, so the row reaches the apply
 * worker at the DDL's commit position, between the row changes made before
 * and after it.  The worker applies the row to its own ddl_queue and then
 * runs the statement in the same transaction, so the DDL, the rows around it
 * and the apply progress commit or abort together.  The exception is an index
 * built online (yb_subscription_online_index_builds), which precedes that
 * transaction.
 *
 * See architecture/design/yb-logical-replication-ddl.md.
 *
 * Copyright (c) YugabyteDB, Inc.
 *
 * IDENTIFICATION
 *	  src/backend/replication/logical/yb_apply_ddl.c
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include "access/xact.h"
#include "catalog/namespace.h"
#include "catalog/partition.h"
#include "catalog/pg_class.h"
#include "catalog/pg_inherits.h"
#include "catalog/pg_subscription_rel.h"
#include "catalog/pg_type.h"
#include "executor/spi.h"
#include "executor/tuptable.h"
#include "miscadmin.h"
#include "nodes/parsenodes.h"
#include "pg_yb_utils.h"
#include "replication/logicallauncher.h"
#include "replication/origin.h"
#include "replication/slot.h"
#include "replication/walreceiver.h"
#include "replication/worker_internal.h"
#include "replication/yb_apply_ddl.h"
#include "storage/ipc.h"
#include "tcop/cmdtag.h"
#include "tcop/dest.h"
#include "tcop/tcopprot.h"
#include "tcop/utility.h"
#include "utils/acl.h"
#include "utils/builtins.h"
#include "utils/guc.h"
#include "utils/jsonb.h"
#include "utils/lsyscache.h"
#include "utils/numeric.h"
#include "utils/rel.h"
#include "utils/snapmgr.h"
#include "utils/usercontext.h"

/* The only yb_data layout this code understands. */
#define YB_DDL_QUEUE_VERSION 1

struct YbReplicatedDdl
{
	int64		ddl_end_time;
	int64		query_id;
	Jsonb	   *data;
};

/* This worker is running a replicated DDL. */
static bool yb_replaying_ddl = false;

/*
 * A subscribed publication is FOR ALL TABLES.  Only a publication command can
 * change that, and replaying one clears it.
 */
static bool yb_publishes_all_tables = false;

/* What yb_leave_publisher_session() has to undo. */
typedef struct YbPublisherSession
{
	int			nestlevel;
	bool		switched_user;
	UserContext user;
} YbPublisherSession;

static List *yb_attached_leaves(Node *stmt);
static void yb_check_attached_leaves(List *leaves, Oid subid);

static const char *const yb_resume_by_hand_hint =
	"Make the change on the subscriber by hand, then insert the entry's key into "
	YB_XCLUSTER_DDL_REPLICATION_NAME "." YB_XCLUSTER_REPLICATED_DDLS_TABLE_NAME ".";

/*
 * Statements replayed.  Checked against the parsed statement, not the row's
 * command_tag: the row is input from another system, and names the role it runs
 * as.
 */
static const CommandTag yb_replicated_ddl_tags[] = {
	CMDTAG_ALTER_AGGREGATE,
	CMDTAG_ALTER_CAST,
	CMDTAG_ALTER_COLLATION,
	CMDTAG_ALTER_DEFAULT_PRIVILEGES,
	CMDTAG_ALTER_DOMAIN,
	CMDTAG_ALTER_EXTENSION,
	CMDTAG_ALTER_FOREIGN_TABLE,
	CMDTAG_ALTER_FUNCTION,
	CMDTAG_ALTER_INDEX,
	CMDTAG_ALTER_MATERIALIZED_VIEW,
	CMDTAG_ALTER_OPERATOR,
	CMDTAG_ALTER_OPERATOR_CLASS,
	CMDTAG_ALTER_OPERATOR_FAMILY,
	CMDTAG_ALTER_POLICY,
	CMDTAG_ALTER_PROCEDURE,
	CMDTAG_ALTER_ROUTINE,
	CMDTAG_ALTER_RULE,
	CMDTAG_ALTER_SCHEMA,
	CMDTAG_ALTER_SEQUENCE,
	CMDTAG_ALTER_STATISTICS,
	CMDTAG_ALTER_TABLE,
	CMDTAG_ALTER_TEXT_SEARCH_CONFIGURATION,
	CMDTAG_ALTER_TEXT_SEARCH_DICTIONARY,
	CMDTAG_ALTER_TEXT_SEARCH_PARSER,
	CMDTAG_ALTER_TEXT_SEARCH_TEMPLATE,
	CMDTAG_ALTER_TRIGGER,
	CMDTAG_ALTER_TYPE,
	CMDTAG_ALTER_VIEW,
	CMDTAG_COMMENT,
	CMDTAG_CREATE_ACCESS_METHOD,
	CMDTAG_CREATE_AGGREGATE,
	CMDTAG_CREATE_CAST,
	CMDTAG_CREATE_COLLATION,
	CMDTAG_CREATE_DOMAIN,
	CMDTAG_CREATE_EXTENSION,
	CMDTAG_CREATE_FOREIGN_DATA_WRAPPER,
	CMDTAG_CREATE_FOREIGN_TABLE,
	CMDTAG_CREATE_FUNCTION,
	CMDTAG_CREATE_INDEX,
	CMDTAG_CREATE_MATERIALIZED_VIEW,
	CMDTAG_CREATE_OPERATOR,
	CMDTAG_CREATE_OPERATOR_CLASS,
	CMDTAG_CREATE_OPERATOR_FAMILY,
	CMDTAG_CREATE_POLICY,
	CMDTAG_CREATE_PROCEDURE,
	CMDTAG_CREATE_ROUTINE,
	CMDTAG_CREATE_RULE,
	CMDTAG_CREATE_SCHEMA,
	CMDTAG_CREATE_SEQUENCE,
	CMDTAG_CREATE_SERVER,
	CMDTAG_CREATE_STATISTICS,
	CMDTAG_CREATE_TABLE,
	CMDTAG_CREATE_TABLE_AS,
	CMDTAG_CREATE_TEXT_SEARCH_CONFIGURATION,
	CMDTAG_CREATE_TEXT_SEARCH_DICTIONARY,
	CMDTAG_CREATE_TEXT_SEARCH_PARSER,
	CMDTAG_CREATE_TEXT_SEARCH_TEMPLATE,
	CMDTAG_CREATE_TRIGGER,
	CMDTAG_CREATE_TYPE,
	CMDTAG_CREATE_USER_MAPPING,
	CMDTAG_CREATE_VIEW,
	CMDTAG_DROP_ACCESS_METHOD,
	CMDTAG_DROP_AGGREGATE,
	CMDTAG_DROP_CAST,
	CMDTAG_DROP_COLLATION,
	CMDTAG_DROP_DOMAIN,
	CMDTAG_DROP_EXTENSION,
	CMDTAG_DROP_FOREIGN_DATA_WRAPPER,
	CMDTAG_DROP_FOREIGN_TABLE,
	CMDTAG_DROP_FUNCTION,
	CMDTAG_DROP_INDEX,
	CMDTAG_DROP_MATERIALIZED_VIEW,
	CMDTAG_DROP_OPERATOR,
	CMDTAG_DROP_OPERATOR_CLASS,
	CMDTAG_DROP_OPERATOR_FAMILY,
	CMDTAG_DROP_OWNED,
	CMDTAG_DROP_POLICY,
	CMDTAG_DROP_PROCEDURE,
	CMDTAG_DROP_ROUTINE,
	CMDTAG_DROP_RULE,
	CMDTAG_DROP_SCHEMA,
	CMDTAG_DROP_SEQUENCE,
	CMDTAG_DROP_SERVER,
	CMDTAG_DROP_STATISTICS,
	CMDTAG_DROP_TABLE,
	CMDTAG_DROP_TEXT_SEARCH_CONFIGURATION,
	CMDTAG_DROP_TEXT_SEARCH_DICTIONARY,
	CMDTAG_DROP_TEXT_SEARCH_PARSER,
	CMDTAG_DROP_TEXT_SEARCH_TEMPLATE,
	CMDTAG_DROP_TRIGGER,
	CMDTAG_DROP_TYPE,
	CMDTAG_DROP_USER_MAPPING,
	CMDTAG_DROP_VIEW,
	CMDTAG_GRANT,
	CMDTAG_IMPORT_FOREIGN_SCHEMA,
	CMDTAG_REFRESH_MATERIALIZED_VIEW,
	CMDTAG_REVOKE,
	CMDTAG_SECURITY_LABEL,
	CMDTAG_SELECT_INTO,
	CMDTAG_TRUNCATE_TABLE,
};

/* Session settings the publisher captures with each DDL. */
static const char *const yb_replicated_ddl_gucs[] = {
#define X(name) name,
#include "postgres/yb-extensions/yb_xcluster_ddl_replication/xcluster_ddl_replication_gucs.def"
#include "postgres/yb-extensions/yb_xcluster_ddl_replication/yb_logical_ddl_replication_gucs.def"
#undef X
};

static JsonbValue *
yb_json_get(JsonbContainer *obj, const char *key, enum jbvType type)
{
	JsonbValue *v = getKeyJsonValueFromContainer(obj, key, strlen(key), NULL);

	return (v != NULL && v->type == type) ? v : NULL;
}

static char *
yb_json_string(JsonbContainer *obj, const char *key)
{
	JsonbValue *v = yb_json_get(obj, key, jbvString);

	return v ? pnstrdup(v->val.string.val, v->val.string.len) : NULL;
}

static bool
yb_json_bool(JsonbContainer *obj, const char *key)
{
	JsonbValue *v = yb_json_get(obj, key, jbvBool);

	return v != NULL && v->val.boolean;
}

/* A nested object or array, or NULL. */
static JsonbContainer *
yb_json_container(JsonbContainer *obj, const char *key)
{
	JsonbValue *v = yb_json_get(obj, key, jbvBinary);

	return v ? v->val.binary.data : NULL;
}

static bool
yb_is_ddl_queue_name(const char *nspname, const char *relname)
{
	return nspname != NULL &&
		strcmp(nspname, YB_XCLUSTER_DDL_REPLICATION_NAME) == 0 &&
		strcmp(relname, YB_XCLUSTER_DDL_QUEUE_TABLE_NAME) == 0;
}

/*
 * The queue is subscribed with nothing to copy, whatever copy_data says.  Its
 * existing rows describe DDL that the subscriber's schema already reflects,
 * and a tablesync worker catching up on it could not run DDL in order.
 */
bool
YbSubscribesDdlQueueWithoutCopy(const RangeVar *rv)
{
	return IsYugaByteEnabled() && yb_subscription_replicate_ddl &&
		yb_is_ddl_queue_name(rv->schemaname, rv->relname);
}

/*
 * Whether rows inserted into the relation are the publisher's DDL.  Recognized
 * by the publisher's name for the table, so a local table of that name that is
 * subscribed to something else is not mistaken for it.  Only the apply worker
 * runs them: the stream a tablesync worker catches up on is not in commit
 * order with the apply worker's, so it stops there instead.
 */
bool
YbIsReplicatedDdlQueue(const LogicalRepRelation *remoterel)
{
	return yb_subscription_replicate_ddl &&
		yb_is_ddl_queue_name(remoterel->nspname, remoterel->relname);
}

static Datum
yb_queue_column(LogicalRepRelMapEntry *rel, TupleTableSlot *slot,
				const char *name, Oid typid)
{
	TupleDesc	desc = RelationGetDescr(rel->localrel);

	for (int i = 0; i < desc->natts; i++)
	{
		Form_pg_attribute att = TupleDescAttr(desc, i);
		Datum		value;
		bool		isnull;

		if (att->attisdropped || strcmp(NameStr(att->attname), name) != 0)
			continue;
		if (att->atttypid != typid)
			break;
		value = slot_getattr(slot, i + 1, &isnull);
		if (isnull)
			break;
		return value;
	}
	ereport(ERROR,
			(errcode(ERRCODE_DATATYPE_MISMATCH),
			 errmsg("cannot read column \"%s\" of replicated DDL queue \"%s.%s\"",
					name, rel->remoterel.nspname, rel->remoterel.relname)));
}

/*
 * Copies the queue row out of slot, whose memory goes away with the executor
 * state that applied it.
 */
YbReplicatedDdl *
YbReadReplicatedDdl(LogicalRepRelMapEntry *rel, TupleTableSlot *slot)
{
	YbReplicatedDdl *ddl = palloc(sizeof(YbReplicatedDdl));

	ddl->ddl_end_time = DatumGetInt64(yb_queue_column(rel, slot, "ddl_end_time",
													  INT8OID));
	ddl->query_id = DatumGetInt64(yb_queue_column(rel, slot, "query_id",
												  INT8OID));
	ddl->data = DatumGetJsonbPCopy(yb_queue_column(rel, slot, "yb_data",
												   JSONBOID));
	return ddl;
}

/* The same for a DELETE, which has the key only. */
YbReplicatedDdl *
YbReadDeletedDdl(LogicalRepRelMapEntry *rel, TupleTableSlot *slot)
{
	YbReplicatedDdl *ddl = palloc0(sizeof(YbReplicatedDdl));

	ddl->ddl_end_time = DatumGetInt64(yb_queue_column(rel, slot, "ddl_end_time",
													  INT8OID));
	ddl->query_id = DatumGetInt64(yb_queue_column(rel, slot, "query_id",
												  INT8OID));
	return ddl;
}

/*
 * False for the ANALYZE entries, which are for xCluster's benefit: the
 * subscriber keeps its own statistics.  Everything else changes the schema at
 * this position, whether this worker runs it or the operator did.
 */
bool
YbReplicatedDdlChangesSchema(YbReplicatedDdl *ddl)
{
	char	   *tag = yb_json_string(&ddl->data->root, "command_tag");

	return tag == NULL || strcmp(tag, GetCommandTagName(CMDTAG_ANALYZE)) != 0;
}

static bool
yb_is_create_index_entry(YbReplicatedDdl *ddl)
{
	char	   *tag = yb_json_string(&ddl->data->root, "command_tag");

	return tag != NULL && strcmp(tag, GetCommandTagName(CMDTAG_CREATE_INDEX)) == 0;
}

/*
 * replicated_ddls holds the queue entries this database has dealt with.  It is
 * also the manual override: an operator who ran a failing DDL by hand inserts
 * its key there and the worker moves on.
 */
static bool
yb_ddl_is_recorded(YbReplicatedDdl *ddl)
{
	Oid			argtypes[] = {INT8OID, INT8OID};
	Datum		values[2];
	bool		found;

	values[0] = Int64GetDatum(ddl->ddl_end_time);
	values[1] = Int64GetDatum(ddl->query_id);

	if (SPI_connect() != SPI_OK_CONNECT)
		elog(ERROR, "SPI_connect failed");
	if (SPI_execute_with_args("SELECT 1 FROM "
							  YB_XCLUSTER_DDL_REPLICATION_NAME "."
							  YB_XCLUSTER_REPLICATED_DDLS_TABLE_NAME
							  " WHERE ddl_end_time = $1 AND query_id = $2",
							  2, argtypes, values, NULL,
							  false /* read_only */ , 1) != SPI_OK_SELECT)
		elog(ERROR, "could not read replicated_ddls");
	found = SPI_processed > 0;
	SPI_finish();
	return found;
}

static void
yb_record_ddl(YbReplicatedDdl *ddl, const char *query, bool manual)
{
	Oid			argtypes[] = {INT8OID, INT8OID, TEXTOID, BOOLOID};
	Datum		values[4];

	values[0] = Int64GetDatum(ddl->ddl_end_time);
	values[1] = Int64GetDatum(ddl->query_id);
	values[2] = CStringGetTextDatum(query);
	values[3] = BoolGetDatum(manual);

	if (SPI_connect() != SPI_OK_CONNECT)
		elog(ERROR, "SPI_connect failed");
	if (SPI_execute_with_args("INSERT INTO "
							  YB_XCLUSTER_DDL_REPLICATION_NAME "."
							  YB_XCLUSTER_REPLICATED_DDLS_TABLE_NAME
							  " (ddl_end_time, query_id, yb_data) VALUES ($1, $2,"
							  " CASE WHEN $4 THEN pg_catalog.jsonb_build_object("
							  "'query', $3, 'manual_replication', true)"
							  " ELSE pg_catalog.jsonb_build_object('query', $3) END)",
							  4, argtypes, values, NULL,
							  false /* read_only */ , 0) != SPI_OK_INSERT)
		elog(ERROR, "could not write replicated_ddls");
	SPI_finish();
}

/*
 * The publisher cleaned up the entry.  This subscription is past it for good,
 * so its key is not needed any more.
 */
void
YbForgetReplicatedDdl(YbReplicatedDdl *ddl)
{
	Oid			argtypes[] = {INT8OID, INT8OID};
	Datum		values[2];

	values[0] = Int64GetDatum(ddl->ddl_end_time);
	values[1] = Int64GetDatum(ddl->query_id);

	if (SPI_connect() != SPI_OK_CONNECT)
		elog(ERROR, "SPI_connect failed");
	if (SPI_execute_with_args("DELETE FROM "
							  YB_XCLUSTER_DDL_REPLICATION_NAME "."
							  YB_XCLUSTER_REPLICATED_DDLS_TABLE_NAME
							  " WHERE ddl_end_time = $1 AND query_id = $2",
							  2, argtypes, values, NULL,
							  false /* read_only */ , 0) != SPI_OK_DELETE)
		elog(ERROR, "could not clean up replicated_ddls");
	SPI_finish();
}

/* The one index a CREATE INDEX made on the publisher, or NULL. */
static char *
yb_new_index_name(JsonbContainer *root)
{
	JsonbContainer *rels = yb_json_container(root, "new_rel_map");
	char	   *name = NULL;

	if (rels == NULL || !JsonContainerIsArray(rels))
		return NULL;
	for (uint32 i = 0; i < JsonContainerSize(rels); i++)
	{
		JsonbValue *elem = getIthJsonbValueFromContainer(rels, i);

		if (elem == NULL || elem->type != jbvBinary ||
			!yb_json_bool(elem->val.binary.data, "is_index"))
			continue;
		if (name != NULL)
			return NULL;
		name = yb_json_string(elem->val.binary.data, "rel_name");
	}
	return name;
}

/* Where replay has to differ from what the publisher ran. */
static void
yb_adjust_replicated_stmt(Node *stmt, JsonbContainer *root)
{
	switch (nodeTag(stmt))
	{
		case T_IndexStmt:
			{
				IndexStmt  *index = (IndexStmt *) stmt;

				/*
				 * An online build commits several times, so it cannot be part
				 * of the apply transaction.  YbBuildReplicatedIndexOnline()
				 * turns it back on.
				 */
				index->concurrent = YB_CONCURRENCY_DISABLED;

				/*
				 * A name the publisher derived could come out different here,
				 * where other indexes may exist, and a later DROP INDEX by
				 * name would then miss.
				 */
				if (index->idxname == NULL)
					index->idxname = yb_new_index_name(root);
				break;
			}
		case T_CreateTableAsStmt:
			{
				CreateTableAsStmt *ctas = (CreateTableAsStmt *) stmt;

				/*
				 * The rows of a new table arrive in the stream.  A
				 * materialized view is not published, so it is filled here.
				 */
				if (ctas->objtype == OBJECT_TABLE)
					ctas->into->skipData = true;
				break;
			}
		case T_SelectStmt:
			{
				SelectStmt *select = (SelectStmt *) stmt;

				if (select->intoClause != NULL)
					select->intoClause->skipData = true;
				break;
			}
		case T_RefreshMatViewStmt:
			((RefreshMatViewStmt *) stmt)->concurrent = false;
			break;

			/*
			 * An index whose build failed exists on the publisher, invalid,
			 * and never got here: failed statements are not queued.  Its later
			 * drop, rename or change has nothing to do then.
			 */
		case T_DropStmt:
			{
				DropStmt   *drop = (DropStmt *) stmt;

				drop->concurrent = false;
				if (drop->removeType == OBJECT_INDEX)
					drop->missing_ok = true;
				break;
			}
		case T_RenameStmt:
			if (((RenameStmt *) stmt)->renameType == OBJECT_INDEX)
				((RenameStmt *) stmt)->missing_ok = true;
			break;
		case T_AlterTableStmt:
			if (((AlterTableStmt *) stmt)->objtype == OBJECT_INDEX)
				((AlterTableStmt *) stmt)->missing_ok = true;
			break;
		default:
			break;
	}
}

static bool
yb_replicated_ddl_tag_supported(CommandTag tag)
{
	for (int i = 0; i < lengthof(yb_replicated_ddl_tags); i++)
	{
		if (yb_replicated_ddl_tags[i] == tag)
			return true;
	}
	return false;
}

static bool
yb_subscribes_publication(const char *pubname)
{
	ListCell   *lc;

	foreach(lc, MySubscription->publications)
	{
		if (strcmp(strVal(lfirst(lc)), pubname) == 0)
			return true;
	}
	return false;
}

static void
yb_publication_unsupported(const char *what)
{
	ereport(ERROR,
			(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
			 errmsg("cannot follow a publication change that %s", what),
			 errhint("%s", yb_resume_by_hand_hint)));
}

/* The local table a publication object names. */
static Oid
yb_publication_table(PublicationObjSpec *obj)
{
	Oid			relid;

	if (obj->pubobjtype != PUBLICATIONOBJ_TABLE)
		yb_publication_unsupported("names a schema");
	if (obj->pubtable->whereClause != NULL || obj->pubtable->columns != NIL)
		yb_publication_unsupported("has a row filter or a column list");
	relid = RangeVarGetRelid(obj->pubtable->relation, AccessShareLock, false);
	if (get_rel_relkind(relid) != RELKIND_RELATION)
		yb_publication_unsupported("names a table that is not a plain table");
	return relid;
}

/*
 * yb_logicalrep_check_copy_target() is left to the tablesync worker: raised
 * here, its error would stop the whole subscription for one table.
 */
static void
yb_add_publication_table(Oid subid, Oid relid)
{
	XLogRecPtr	statelsn;

	if (GetSubscriptionRelState(subid, relid, &statelsn) != SUBREL_STATE_UNKNOWN)
		return;
	AddSubscriptionRelState(subid, relid, SUBREL_STATE_INIT, InvalidXLogRecPtr,
							true);
}

static void
yb_remove_publication_table(Oid subid, Oid relid)
{
	XLogRecPtr	statelsn;
	char		state = GetSubscriptionRelState(subid, relid, &statelsn);

	if (state == SUBREL_STATE_UNKNOWN ||
		yb_is_ddl_queue_name(get_namespace_name(get_rel_namespace(relid)),
							 get_rel_name(relid)))
		return;

	/* YbSyncTablesBeforeDdl() left no copy in flight. */
	if (state != SUBREL_STATE_READY &&
		!YbReplicatedDdlDropsSync(subid, relid, state))
		elog(ERROR, "table %u is still synchronizing", relid);
	RemoveSubscriptionRel(subid, relid);
}

/*
 * The subscriber does not run publication commands; it follows the table list
 * of the publications it subscribes to, as REFRESH PUBLICATION would at this
 * position.  With several publications it cannot tell whether a table leaves
 * them all, so only additions are followed then.
 */
static void
yb_follow_publication(AlterPublicationStmt *stmt, Oid subid)
{
	List	   *relids = NIL;
	ListCell   *lc;

	if (!yb_subscribes_publication(stmt->pubname) || stmt->pubobjects == NIL)
		return;
	foreach(lc, stmt->pubobjects)
		relids = lappend_oid(relids, yb_publication_table(lfirst_node(PublicationObjSpec, lc)));

	if (stmt->action != AP_AddObjects &&
		list_length(MySubscription->publications) > 1)
		yb_publication_unsupported("removes tables from one of several subscribed publications");

	switch (stmt->action)
	{
		case AP_AddObjects:
			foreach(lc, relids)
				yb_add_publication_table(subid, lfirst_oid(lc));
			break;
		case AP_DropObjects:
			foreach(lc, relids)
				yb_remove_publication_table(subid, lfirst_oid(lc));
			break;
		case AP_SetObjects:
			foreach(lc, GetSubscriptionRelations(subid, true, false, false))
			{
				SubscriptionRelState *rstate = lfirst(lc);

				if (!list_member_oid(relids, rstate->relid))
					yb_remove_publication_table(subid, rstate->relid);
			}
			foreach(lc, relids)
				yb_add_publication_table(subid, lfirst_oid(lc));
			break;
	}
	CommandCounterIncrement();
}

static bool
yb_is_publication_stmt(Node *stmt)
{
	return IsA(stmt, CreatePublicationStmt) ||
		IsA(stmt, AlterPublicationStmt) ||
		(IsA(stmt, DropStmt) &&
		 ((DropStmt *) stmt)->removeType == OBJECT_PUBLICATION);
}

/* With the rights the subscription owner has to change the setting. */
static void
yb_set_for_ddl(const char *name, const char *value)
{
	(void) set_config_option(name, value,
							 superuser() ? PGC_SUSET : PGC_USERSET,
							 PGC_S_SESSION, GUC_ACTION_SAVE, true, 0, false);
}

/* The one statement of an entry, changed where replay has to differ. */
static RawStmt *
yb_parse_replicated_ddl(JsonbContainer *root, const char *query)
{
	List	   *raw_list = pg_parse_query(query);
	RawStmt    *raw;

	if (list_length(raw_list) != 1)
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("replicated DDL is not a single statement")));
	raw = linitial_node(RawStmt, raw_list);
	yb_adjust_replicated_stmt(raw->stmt, root);
	return raw;
}

/* The role that ran the DDL, or InvalidOid if the entry names none. */
static Oid
yb_publisher_role(JsonbContainer *root)
{
	char	   *user = yb_json_string(root, "user");
	Oid			roleid;

	if (user == NULL)
		return InvalidOid;

	/*
	 * No fallback to the subscription owner: the object would get another
	 * owner than on the publisher, and a later GRANT or ALTER ... OWNER naming
	 * the role would fail anyway.
	 */
	roleid = get_role_oid(user, true);
	if (!OidIsValid(roleid))
		ereport(ERROR,
				(errcode(ERRCODE_UNDEFINED_OBJECT),
				 errmsg("role \"%s\" does not exist", user),
				 errdetail("The publisher ran this statement as that role."),
				 errhint("Create the role on the subscriber.")));
	return roleid;
}

/*
 * Takes on the publisher session's schema and the settings it captured, until
 * the returned GUC nest level or the transaction ends.
 */
static int
yb_adopt_publisher_settings(JsonbContainer *root)
{
	JsonbContainer *variables = yb_json_container(root, "variables");
	char	   *schema = yb_json_string(root, "schema");
	int			nestlevel = NewGUCNestLevel();

	if (schema != NULL)
		yb_set_for_ddl("search_path", quote_identifier(schema));
	if (variables != NULL && JsonContainerIsObject(variables))
	{
		for (int i = 0; i < lengthof(yb_replicated_ddl_gucs); i++)
		{
			const char *name = yb_replicated_ddl_gucs[i];
			char	   *value = yb_json_string(variables, name);

			/* The publisher's tablespaces need not exist here. */
			if (value != NULL && strcmp(name, "default_tablespace") != 0)
				yb_set_for_ddl(name, value);
		}
	}
	return nestlevel;
}

/*
 * The same, and its role.  Nothing the statement calls can change the role
 * again, as when row changes are applied with a table owner's rights.
 */
static void
yb_adopt_publisher_session(JsonbContainer *root, YbPublisherSession *session)
{
	Oid			roleid;

	session->nestlevel = yb_adopt_publisher_settings(root);
	roleid = yb_publisher_role(root);
	session->switched_user = OidIsValid(roleid);
	if (session->switched_user)
		SwitchToUntrustedUser(roleid, &session->user);
}

/* Settings the statement changed go too. */
static void
yb_leave_publisher_session(YbPublisherSession *session)
{
	if (session->switched_user)
		RestoreUserContext(&session->user);
	AtEOXact_GUC(false, session->nestlevel);
}

static void
yb_process_replicated_stmt(RawStmt *raw, const char *query,
						   ProcessUtilityContext context)
{
	List	   *query_list;
	List	   *plan_list;
	Query	   *analyzed;
	CommandTag	tag;

	query_list = pg_analyze_and_rewrite_fixedparams(raw, query, NULL, 0, NULL);
	if (list_length(query_list) != 1)
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("replicated DDL is not a single statement")));
	analyzed = linitial_node(Query, query_list);
	tag = CreateCommandTag((Node *) analyzed);
	if (analyzed->commandType != CMD_UTILITY ||
		!yb_replicated_ddl_tag_supported(tag))
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("cannot replay replicated statement of type %s",
						GetCommandTagName(tag))));

	plan_list = pg_plan_queries(query_list, query, 0, NULL);
	ProcessUtility(linitial_node(PlannedStmt, plan_list), query,
				   false /* readOnlyTree */ , context,
				   NULL, NULL, None_Receiver, NULL);
}

/*
 * An online build commits several times, so it runs before the transaction of
 * its entry and can be interrupted, or finish without the entry being recorded.
 * The index has a name of its own until that transaction renames it: whatever
 * has this name is this entry's, and an index that merely has the final name is
 * never taken for it.  It includes the subscription, because another one can
 * follow the same queue and must not drop the index this one is building.
 */
static char *
yb_online_index_name(YbReplicatedDdl *ddl)
{
	return psprintf("yb_ddl_index_%u_" INT64_FORMAT "_" INT64_FORMAT,
					MySubscription->oid, ddl->ddl_end_time, ddl->query_id);
}

/* The qualified name of the index an online build left, or NULL. */
static char *
yb_find_online_index(YbReplicatedDdl *ddl, bool *valid)
{
	MemoryContext callercxt = CurrentMemoryContext;
	Oid			argtypes[] = {TEXTOID};
	Datum		values[1];
	char	   *name = NULL;

	values[0] = CStringGetTextDatum(yb_online_index_name(ddl));

	if (SPI_connect() != SPI_OK_CONNECT)
		elog(ERROR, "SPI_connect failed");
	if (SPI_execute_with_args("SELECT pg_catalog.format('%I.%I', n.nspname, c.relname),"
							  " i.indisvalid FROM pg_catalog.pg_class c"
							  " JOIN pg_catalog.pg_index i ON i.indexrelid = c.oid"
							  " JOIN pg_catalog.pg_namespace n ON n.oid = c.relnamespace"
							  " WHERE c.relname = $1::pg_catalog.name",
							  1, argtypes, values, NULL,
							  false /* read_only */ , 1) != SPI_OK_SELECT)
		elog(ERROR, "could not look up index of replicated DDL");
	if (SPI_processed > 0)
	{
		bool		isnull;

		name = MemoryContextStrdup(callercxt,
								   SPI_getvalue(SPI_tuptable->vals[0],
												SPI_tuptable->tupdesc, 1));
		*valid = DatumGetBool(SPI_getbinval(SPI_tuptable->vals[0],
											SPI_tuptable->tupdesc, 2, &isnull));
	}
	SPI_finish();
	return name;
}

static void
yb_run_on_online_index(const char *cmd)
{
	if (SPI_connect() != SPI_OK_CONNECT)
		elog(ERROR, "SPI_connect failed");
	if (SPI_execute(cmd, false /* read_only */ , 0) != SPI_OK_UTILITY)
		elog(ERROR, "could not run \"%s\"", cmd);
	SPI_finish();
}

/*
 * Gives a finished online build its real name, and drops one that was
 * interrupted or, without a name to give, is not needed any more.  Returns
 * whether the entry's index is now there.  Runs whatever
 * yb_subscription_online_index_builds says now.
 */
static bool
yb_adopt_online_index(YbReplicatedDdl *ddl, const char *idxname)
{
	bool		valid;
	char	   *built = yb_find_online_index(ddl, &valid);

	if (built == NULL)
		return false;
	if (valid && idxname != NULL)
	{
		yb_run_on_online_index(psprintf("ALTER INDEX %s RENAME TO %s", built,
										quote_identifier(idxname)));
		return true;
	}
	yb_run_on_online_index(psprintf("DROP INDEX %s", built));
	return false;
}

/* Runs the statement as the publisher's session would have. */
static void
yb_run_replicated_ddl(YbReplicatedDdl *ddl, const char *query, Oid subid)
{
	JsonbContainer *root = &ddl->data->root;
	RawStmt    *raw = yb_parse_replicated_ddl(root, query);
	YbPublisherSession session;
	List	   *attached;

	yb_adopt_publisher_session(root, &session);

	/* Resolved with the publisher's search_path, but not run. */
	if (yb_is_publication_stmt(raw->stmt))
	{
		yb_publishes_all_tables = false;
		if (IsA(raw->stmt, AlterPublicationStmt))
			yb_follow_publication((AlterPublicationStmt *) raw->stmt, subid);
		yb_leave_publisher_session(&session);
		return;
	}

	if (IsA(raw->stmt, IndexStmt) &&
		yb_adopt_online_index(ddl, ((IndexStmt *) raw->stmt)->idxname))
	{
		yb_leave_publisher_session(&session);
		return;
	}

	/*
	 * Not top level: the statement joins the apply transaction, and anything
	 * that must run outside a transaction is refused.
	 */
	yb_process_replicated_stmt(raw, query, PROCESS_UTILITY_QUERY);
	CommandCounterIncrement();
	attached = yb_attached_leaves(raw->stmt);

	yb_leave_publisher_session(&session);
	yb_check_attached_leaves(attached, subid);
}

/* Another connection: the apply worker's own is busy streaming. */
static WalReceiverConn *
yb_connect_publisher(void)
{
	char	   *err;
	WalReceiverConn *wrconn;

	wrconn = walrcv_connect(MySubscriptionConninfo, true, true,
							MySubscription->passwordrequired &&
							!MySubscription->ownersuperuser,
							MySubscription->name, &err);
	if (wrconn == NULL)
		ereport(ERROR,
				(errcode(ERRCODE_CONNECTION_FAILURE),
				 errmsg("could not connect to the publisher: %s", err)));
	return wrconn;
}

/*
 * Whether the publisher sends the rows of a table that this DDL created or
 * attached as a partition.  A table that only a later ALTER PUBLICATION ... ADD
 * TABLE publishes does not count: the rows it has by then have to be copied,
 * which following that statement does.
 *
 * The publisher answers as of now, when the table may have been detached, moved
 * or dropped again.  So ask about the schema it is in and the tables it is a
 * partition of here, and not about the table itself.
 */
static bool
yb_published_from_creation(Oid relid, bool subscribed)
{
	Oid			row[4] = {BOOLOID, BOOLOID, BOOLOID, BOOLOID};
	char	   *nspname = get_namespace_name(get_rel_namespace(relid));
	char	   *relname = get_rel_name(relid);
	List	   *ancestors = NIL;
	ListCell   *lc;
	WalReceiverConn *wrconn;
	WalRcvExecResult *res;
	StringInfoData pubs;
	StringInfoData parents;
	StringInfoData cmd;
	TupleTableSlot *slot;
	bool		isnull;
	bool		by_parent;
	bool		by_name;
	bool		by_schema;

	if (yb_publishes_all_tables)
		return true;

	if (get_rel_relispartition(relid))
		ancestors = get_partition_ancestors(relid);
	initStringInfo(&parents);
	foreach(lc, ancestors)
	{
		Oid			parent = lfirst_oid(lc);
		char	   *parent_nsp;

		parent_nsp = get_namespace_name(get_rel_namespace(parent));
		parent_nsp = quote_literal_cstr(parent_nsp);
		appendStringInfo(&parents,
						 " OR EXISTS (SELECT FROM t WHERE nspname = %s AND relname = %s)"
						 " OR EXISTS (SELECT FROM s WHERE nspname = %s)",
						 parent_nsp, quote_literal_cstr(get_rel_name(parent)),
						 parent_nsp);
	}

	initStringInfo(&pubs);
	GetPublicationsStr(MySubscription->publications, &pubs, true);
	initStringInfo(&cmd);
	appendStringInfo(&cmd,
					 "WITH p AS (SELECT oid, puballtables FROM pg_catalog.pg_publication"
					 " WHERE pubname IN (%s)),"
					 " t AS (SELECT n.nspname, c.relname FROM p"
					 " JOIN pg_catalog.pg_publication_rel pr ON pr.prpubid = p.oid"
					 " JOIN pg_catalog.pg_class c ON c.oid = pr.prrelid"
					 " JOIN pg_catalog.pg_namespace n ON n.oid = c.relnamespace),"
					 " s AS (SELECT n.nspname FROM p"
					 " JOIN pg_catalog.pg_publication_namespace pn ON pn.pnpubid = p.oid"
					 " JOIN pg_catalog.pg_namespace n ON n.oid = pn.pnnspid)"
					 " SELECT coalesce((SELECT bool_or(puballtables) FROM p), false),"
					 " false%s,"
					 " EXISTS (SELECT FROM t WHERE nspname = %s AND relname = %s),"
					 " EXISTS (SELECT FROM s WHERE nspname = %s)",
					 pubs.data, parents.data, quote_literal_cstr(nspname),
					 quote_literal_cstr(relname), quote_literal_cstr(nspname));

	wrconn = yb_connect_publisher();
	res = walrcv_exec(wrconn, cmd.data, lengthof(row), row);
	if (res->status != WALRCV_OK_TUPLES)
		ereport(ERROR,
				(errcode(ERRCODE_CONNECTION_FAILURE),
				 errmsg("could not fetch the publications of table \"%s.%s\" from the publisher: %s",
						nspname, relname, res->err)));
	slot = MakeSingleTupleTableSlot(res->tupledesc, &TTSOpsMinimalTuple);
	if (!tuplestore_gettupleslot(res->tuplestore, true, false, slot))
		elog(ERROR, "the publisher returned no row");
	yb_publishes_all_tables = DatumGetBool(slot_getattr(slot, 1, &isnull));
	by_parent = DatumGetBool(slot_getattr(slot, 2, &isnull));
	by_name = DatumGetBool(slot_getattr(slot, 3, &isnull));
	by_schema = DatumGetBool(slot_getattr(slot, 4, &isnull));
	ExecDropSingleTupleTableSlot(slot);
	walrcv_clear_result(res);
	walrcv_disconnect(wrconn);

	if (yb_publishes_all_tables)
		return true;
	if (!by_parent && !by_schema)
		return false;

	/* It was published before it was attached. */
	if (subscribed && (by_name || by_schema))
		return true;

	if (yb_walrcv_publisher_is_yb)
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("the publisher does not send the rows of table \"%s.%s\"",
						nspname, relname),
				 errdetail("It joined a publication through its partitioned table or its schema."),
				 errhint("Run the statement on the subscriber by hand, insert the entry's key into %s.%s, and add the table to the publication by name.",
						 YB_XCLUSTER_DDL_REPLICATION_NAME,
						 YB_XCLUSTER_REPLICATED_DDLS_TABLE_NAME)));
	return true;
}

/*
 * All rows of a table that is published from its creation follow in the stream.
 * Subscribe to it at this position with nothing to copy.
 *
 * That includes partitioned tables: under publish_via_partition_root the rows
 * come as rows of the topmost one.  The partitions are subscribed all the same,
 * so that one that is detached later goes on receiving rows.
 */
static void
yb_subscribe_new_tables(JsonbContainer *root, Oid subid)
{
	JsonbContainer *rels = yb_json_container(root, "new_rel_map");

	if (rels == NULL || !JsonContainerIsArray(rels))
		return;
	for (uint32 i = 0; i < JsonContainerSize(rels); i++)
	{
		JsonbValue *elem = getIthJsonbValueFromContainer(rels, i);
		JsonbContainer *entry;
		char	   *nspname;
		char	   *relname;
		Oid			nspid;
		Oid			relid;
		char		relkind;
		XLogRecPtr	statelsn;

		if (elem == NULL || elem->type != jbvBinary)
			continue;
		entry = elem->val.binary.data;
		if (yb_json_bool(entry, "is_index"))
			continue;
		nspname = yb_json_string(entry, "rel_namespace");
		relname = yb_json_string(entry, "rel_name");
		if (nspname == NULL || relname == NULL)
			continue;
		nspid = get_namespace_oid(nspname, true);
		if (!OidIsValid(nspid))
			continue;
		relid = get_relname_relid(relname, nspid);
		if (!OidIsValid(relid))
			continue;
		relkind = get_rel_relkind(relid);

		/* The map also lists rewritten and truncated tables. */
		if ((relkind != RELKIND_RELATION && relkind != RELKIND_PARTITIONED_TABLE) ||
			GetSubscriptionRelState(subid, relid, &statelsn) != SUBREL_STATE_UNKNOWN ||
			!yb_published_from_creation(relid, false))
			continue;
		AddSubscriptionRelState(subid, relid, SUBREL_STATE_READY,
								InvalidXLogRecPtr, true);
	}
}

/* The tables that hold the rows of the partitions a statement attaches. */
static List *
yb_attached_leaves(Node *stmt)
{
	List	   *leaves = NIL;
	ListCell   *lc;

	if (!IsA(stmt, AlterTableStmt) ||
		((AlterTableStmt *) stmt)->objtype != OBJECT_TABLE)
		return NIL;
	foreach(lc, ((AlterTableStmt *) stmt)->cmds)
	{
		AlterTableCmd *cmd = lfirst_node(AlterTableCmd, lc);
		Oid			relid;
		ListCell   *lc2;

		if (cmd->subtype != AT_AttachPartition)
			continue;
		/* Under IF EXISTS neither table has to exist. */
		relid = RangeVarGetRelid(castNode(PartitionCmd, cmd->def)->name,
								 NoLock, true);
		if (!OidIsValid(relid))
			continue;
		foreach(lc2, find_all_inheritors(relid, NoLock, NULL))
		{
			if (get_rel_relkind(lfirst_oid(lc2)) == RELKIND_RELATION)
				leaves = lappend_oid(leaves, lfirst_oid(lc2));
		}
	}
	return leaves;
}

/*
 * Stops the subscriber if a partition was attached to a table that is published
 * by name: a YugabyteDB publisher does not send its rows (#40512).
 */
static void
yb_check_attached_leaves(List *leaves, Oid subid)
{
	ListCell   *lc;

	foreach(lc, leaves)
	{
		Oid			relid = lfirst_oid(lc);
		XLogRecPtr	statelsn;

		(void) yb_published_from_creation(relid,
										  GetSubscriptionRelState(subid, relid, &statelsn) != SUBREL_STATE_UNKNOWN);
	}
}

/* Whether this backend is an apply worker running a replicated DDL. */
bool
YbIsReplayingDdl(void)
{
	return yb_replaying_ddl;
}

/*
 * The statement as it may appear in the log.  Those that take foreign-data
 * options can contain a password, so only their kind is logged.
 */
static const char *
yb_ddl_log_text(YbReplicatedDdl *ddl, const char *query)
{
	char	   *tag = yb_json_string(&ddl->data->root, "command_tag");

	if (query == NULL)
		return "(unknown)";
	switch (tag ? GetCommandTagEnum(tag) : CMDTAG_UNKNOWN)
	{
		case CMDTAG_ALTER_FOREIGN_DATA_WRAPPER:
		case CMDTAG_ALTER_FOREIGN_TABLE:
		case CMDTAG_ALTER_SERVER:
		case CMDTAG_ALTER_USER_MAPPING:
		case CMDTAG_CREATE_FOREIGN_DATA_WRAPPER:
		case CMDTAG_CREATE_FOREIGN_TABLE:
		case CMDTAG_CREATE_SERVER:
		case CMDTAG_CREATE_USER_MAPPING:
		case CMDTAG_IMPORT_FOREIGN_SCHEMA:
			return psprintf("%s (statement not shown, its options can contain a password)",
							tag);
		default:
			return query;
	}
}

typedef struct YbDdlErrorContext
{
	YbReplicatedDdl *ddl;
	const char *query;
} YbDdlErrorContext;

static void
yb_ddl_error_callback(void *arg)
{
	YbDdlErrorContext *ctx = (YbDdlErrorContext *) arg;

	errcontext("replaying replicated DDL (ddl_end_time " INT64_FORMAT
			   ", query_id " INT64_FORMAT "): %s",
			   ctx->ddl->ddl_end_time, ctx->ddl->query_id,
			   yb_ddl_log_text(ctx->ddl, ctx->query));
}

static bool
yb_ddl_version_known(JsonbContainer *root)
{
	JsonbValue *version = yb_json_get(root, "version", jbvNumeric);

	return version != NULL &&
		DatumGetInt32(DirectFunctionCall1(numeric_int4,
										  NumericGetDatum(version->val.numeric))) == YB_DDL_QUEUE_VERSION;
}

/*
 * Builds the index of a CREATE INDEX entry online, if that is asked for and the
 * index can be: under a name of its own, for YbExecuteReplicatedDdl() to rename.
 * Anything else, errors included, is left to that function.
 *
 * Must be called before the entry's transaction has changed anything.  As in
 * YbSyncTablesBeforeDdl(), the worker disconnects and in the end restarts to get
 * the transaction again: the publisher drops a connection that is silent for
 * wal_sender_timeout, which would count as an apply error.
 */
void
YbBuildReplicatedIndexOnline(YbReplicatedDdl *ddl)
{
	JsonbContainer *root = &ddl->data->root;
	YbDdlErrorContext ctx = {.ddl = ddl,.query = yb_json_string(root, "query")};
	ErrorContextCallback errcallback;
	RawStmt    *raw;
	IndexStmt  *stmt;
	Oid			heapid;
	Oid			roleid;
	bool		valid = false;
	bool		recorded;
	YbPublisherSession session;

	if (!yb_subscription_online_index_builds || !yb_is_create_index_entry(ddl) ||
		!yb_ddl_version_known(root) || ctx.query == NULL ||
		yb_json_bool(root, "manual_replication") ||
		yb_json_string(root, "unsupported") != NULL)
		return;

	/* May not return, as in YbExecuteReplicatedDdl(). */
	YbSyncTablesBeforeDdl(YbPosBeforeRemoteXact());

	errcallback.callback = yb_ddl_error_callback;
	errcallback.arg = &ctx;
	errcallback.previous = error_context_stack;
	error_context_stack = &errcallback;

	PushActiveSnapshot(GetTransactionSnapshot());
	raw = yb_parse_replicated_ddl(root, ctx.query);
	stmt = (IndexStmt *) raw->stmt;
	/* As the subscription owner: the publisher's role may not read it. */
	recorded = yb_ddl_is_recorded(ddl);
	yb_adopt_publisher_session(root, &session);
	heapid = IsA(stmt, IndexStmt) ?
		RangeVarGetRelid(stmt->relation, NoLock, true) : InvalidOid;

	/* A build that has finished only needs its name. */
	if (!OidIsValid(heapid) || stmt->idxname == NULL ||
		(get_rel_relkind(heapid) != RELKIND_RELATION &&
		 get_rel_relkind(heapid) != RELKIND_MATVIEW) ||
		OidIsValid(get_relname_relid(stmt->idxname,
									 get_rel_namespace(heapid))) ||
		recorded ||
		(yb_find_online_index(ddl, &valid) != NULL && valid))
	{
		yb_leave_publisher_session(&session);
		PopActiveSnapshot();
		error_context_stack = errcallback.previous;
		return;
	}

	ereport(LOG,
			(errmsg("logical replication builds the index of a replicated DDL online"),
			 errdetail("%s", ctx.query)));

	/* Nor may any commit of the build carry the remote transaction's origin. */
	PopActiveSnapshot();
	YbAbortRemoteXact();
	walrcv_disconnect(LogRepWorkerWalRcvConn);
	LogRepWorkerWalRcvConn = NULL;

	yb_replaying_ddl = true;

	/* What an interrupted build left cannot be continued. */
	StartTransactionCommand();
	PushActiveSnapshot(GetTransactionSnapshot());
	yb_adopt_publisher_session(root, &session);
	yb_adopt_online_index(ddl, NULL);
	yb_leave_publisher_session(&session);
	PopActiveSnapshot();
	CommitTransactionCommand();

	/*
	 * The build's first commit ends the settings; the rest needs none.  The
	 * role is one of them here, because a security context must not outlive a
	 * transaction.  It only decides whether the build is allowed: DefineIndex()
	 * switches to the table's owner, in a restricted context, before it
	 * evaluates anything.
	 */
	StartTransactionCommand();
	(void) yb_adopt_publisher_settings(root);
	roleid = yb_publisher_role(root);
	if (OidIsValid(roleid))
		yb_set_for_ddl("role", GetUserNameFromId(roleid, false));
	PushActiveSnapshot(GetTransactionSnapshot());
	MemoryContextSwitchTo(ApplyMessageContext);
	stmt->idxname = yb_online_index_name(ddl);
	stmt->concurrent = YB_CONCURRENCY_IMPLICIT_ENABLED;
	yb_process_replicated_stmt(raw, ctx.query, PROCESS_UTILITY_TOPLEVEL);
	/* An online build pops the snapshot. */
	if (ActiveSnapshotSet())
		PopActiveSnapshot();
	CommitTransactionCommand();

	ereport(LOG,
			(errmsg("logical replication apply worker for subscription \"%s\" will restart to replay a replicated DDL",
					MySubscription->name)));
	ApplyLauncherForgetWorkerStartTime(MySubscription->oid);
	proc_exit(0);
}

/*
 * Runs the DDL a queue row describes, unless this database already dealt with
 * it.  Must be called in the apply transaction after the row was applied.
 */
void
YbExecuteReplicatedDdl(YbReplicatedDdl *ddl, Oid subid)
{
	JsonbContainer *root = &ddl->data->root;
	YbDdlErrorContext ctx = {.ddl = ddl,.query = yb_json_string(root, "query")};
	ErrorContextCallback errcallback;
	bool		manual;
	char	   *unsupported;
	bool		ran = false;

	/* May not return: the worker restarts and applies the transaction again. */
	if (YbReplicatedDdlChangesSchema(ddl))
		YbSyncTablesBeforeDdl(YbPosBeforeRemoteXact());

	errcallback.callback = yb_ddl_error_callback;
	errcallback.arg = &ctx;
	errcallback.previous = error_context_stack;
	error_context_stack = &errcallback;

	if (yb_ddl_is_recorded(ddl))
	{
		bool		valid;

		/* The operator took over after an online build that failed. */
		if (yb_is_create_index_entry(ddl) &&
			yb_find_online_index(ddl, &valid) != NULL)
		{
			YbPublisherSession session;

			yb_adopt_publisher_session(root, &session);
			yb_replaying_ddl = true;
			yb_adopt_online_index(ddl, NULL);
			yb_replaying_ddl = false;
			yb_leave_publisher_session(&session);
		}
		error_context_stack = errcallback.previous;
		ereport(LOG,
				(errmsg("logical replication skips replicated DDL already recorded in %s",
						YB_XCLUSTER_REPLICATED_DDLS_TABLE_NAME),
				 errdetail("%s", yb_ddl_log_text(ddl, ctx.query))));
		return;
	}

	if (!yb_ddl_version_known(root))
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("replicated DDL has an unsupported format version")));
	if (ctx.query == NULL)
		ereport(ERROR,
				(errcode(ERRCODE_PROTOCOL_VIOLATION),
				 errmsg("replicated DDL has no query")));

	/* A manual entry is run by the operator. */
	manual = yb_json_bool(root, "manual_replication");

	/* The publisher ran a statement it knew the subscriber cannot replay. */
	unsupported = yb_json_string(root, "unsupported");
	if (!manual && unsupported != NULL)
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("replicated DDL cannot be replayed: %s", unsupported),
				 errhint("%s", yb_resume_by_hand_hint)));

	if (!manual && YbReplicatedDdlChangesSchema(ddl))
	{
		yb_replaying_ddl = true;
		yb_run_replicated_ddl(ddl, ctx.query, subid);
		yb_replaying_ddl = false;
		yb_subscribe_new_tables(root, subid);
		ran = true;
	}

	yb_record_ddl(ddl, ctx.query, manual);

	error_context_stack = errcallback.previous;

	if (ran)
		ereport(LOG,
				(errmsg("logical replication replayed replicated DDL"),
				 errdetail("%s", yb_ddl_log_text(ddl, ctx.query))));
	else if (manual)
		ereport(LOG,
				(errmsg("logical replication did not run a replicated DDL that is marked for manual replication"),
				 errdetail("%s", yb_ddl_log_text(ddl, ctx.query)),
				 errhint("Make the change on the subscriber by hand if it is still missing.")));
}

/*
 * A replicated DDL is dropping a table that has not started its copy, or a
 * replayed publication change takes it out of the subscription:
 * YbSyncTablesBeforeDdl() left no copy in flight.  The publisher has dropped the
 * table or no longer publishes it, so it must not synchronize any more.  Clean up
 * what RemoveSubscriptionRel() refuses to leave behind and let the caller remove
 * the table.
 */
bool
YbReplicatedDdlDropsSync(Oid subid, Oid relid, char state)
{
	char		originname[NAMEDATALEN];
	char		slotname[NAMEDATALEN];
	WalReceiverConn *wrconn;

	if (!yb_replaying_ddl || subid != MySubscription->oid ||
		(state != SUBREL_STATE_INIT && state != SUBREL_STATE_DATASYNC) ||
		get_rel_relkind(relid) == RELKIND_SEQUENCE)
		return false;

	logicalrep_worker_stop(WORKERTYPE_TABLESYNC, subid, relid);

	wrconn = yb_connect_publisher();
	ReplicationSlotNameForTablesync(subid, relid, slotname, sizeof(slotname));
	ReplicationSlotDropAtPubNode(wrconn, slotname, true);
	walrcv_disconnect(wrconn);

	ReplicationOriginNameForLogicalRep(subid, relid, originname,
									   sizeof(originname));
	replorigin_drop_by_name(originname, true, false);
	return true;
}
